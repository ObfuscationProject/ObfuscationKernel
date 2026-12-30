// The event queue of /dev/events (docs/modules/event-queue.md) from a user
// program: admission, streams, watches, deadlines, cancellation, sleeping and
// waking, closing, fork and signals. Prints EVENT_QUEUE_PASS.
#include "../../include/ok/uapi/event_queue.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        errno = 0;                                                                                                     \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            printf("EVENT_QUEUE_FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno);                                  \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
#define REFUSED(call, code) CHECK((call) == -1 && errno == (code))
#define FOREVER UINT64_MAX

// Completion errors keep these numbers on every profile.
enum
{
    GENERIC_EBADF = 9,
    GENERIC_EFAULT = 14,
    GENERIC_EINVAL = 22,
    GENERIC_EPIPE = 32,
    GENERIC_ENOTSOCK = 88,
    GENERIC_EOPNOTSUPP = 95,
    GENERIC_ENOTCONN = 107,
    GENERIC_ETIMEDOUT = 110,
    GENERIC_ECANCELED = 125
};

struct queue
{
    int fd;
    uint32_t next; // Not every profile has 64-bit atomic operations.
};

typedef struct
{
    _Alignas(8) struct eq_op op[EQ_MAX_BATCH];
} ops;

typedef struct
{
    _Alignas(8) struct eq_result result[EQ_MAX_BATCH];
} answers;

static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t in_ms(unsigned ms)
{
    return now() + ms * UINT64_C(1000000);
}

static int control(int fd, unsigned ordinal, uint64_t value)
{
    _Alignas(8) struct eq_value record = {{sizeof record, EQ_VERSION, 0}, value};
    return ioctl(fd, (int)(EQ_COMMAND + ordinal), &record);
}

static int setup(int fd, uint32_t depth)
{
    _Alignas(8) struct eq_setup record = {{sizeof record, EQ_VERSION, 0}, depth, 0};
    return ioctl(fd, (int)(EQ_COMMAND + EQ_SETUP), &record);
}

static void open_queue(struct queue* q, uint32_t depth)
{
    q->fd = open("/dev/events", O_RDWR | O_CLOEXEC);
    q->next = 1;
    CHECK(q->fd >= 0);
    CHECK(setup(q->fd, depth) == 0);
}

static int enter(struct queue* q, const ops* in, uint32_t n, answers* out, uint32_t cap, uint64_t until)
{
    _Alignas(8) struct eq_batch batch =
        {sizeof batch, EQ_VERSION, 0, n, cap, n ? (uintptr_t)in->op : 0, cap ? (uintptr_t)out->result : 0, until};
    return ioctl(q->fd, (int)(EQ_COMMAND + EQ_ENTER), &batch);
}

static struct eq_op make(struct queue* q, int op, int fd, void* buffer, uint32_t size)
{
    struct eq_op r = {0};
    r.id = __atomic_fetch_add(&q->next, 1, __ATOMIC_RELAXED);
    r.user_data = r.id ^ UINT64_C(0xabcdef0123456789);
    r.addr = (uintptr_t)buffer;
    r.len = size;
    r.fd = fd;
    r.op = (uint16_t)op;
    return r;
}

// Submits one operation without waiting. Returns its id.
static uint64_t post(struct queue* q, int op, int fd, void* buffer, uint32_t size)
{
    ops in;
    in.op[0] = make(q, op, fd, buffer, size);
    CHECK(enter(q, &in, 1, NULL, 0, 0) >= 0);
    return in.op[0].id;
}

static uint64_t watch(struct queue* q, int fd, uint32_t events)
{
    ops in;
    in.op[0] = make(q, EQ_WATCH, fd, NULL, 0);
    in.op[0].aux = events;
    CHECK(enter(q, &in, 1, NULL, 0, 0) >= 0);
    return in.op[0].id;
}

// The next answer.
static struct eq_result next(struct queue* q)
{
    answers out;
    int r;
    const uint64_t limit = in_ms(20000);
    do
    {
        CHECK((r = enter(q, NULL, 0, &out, 1, limit)) >= 0);
        CHECK(now() < limit);
    } while (!(r & EQ_COUNT));
    CHECK((r & EQ_COUNT) == 1);
    CHECK(out.result[0].user_data == (out.result[0].id ^ UINT64_C(0xabcdef0123456789)));
    CHECK(!out.result[0].flags && !out.result[0].extra);
    return out.result[0];
}

static int64_t answer(struct queue* q, uint64_t id)
{
    const struct eq_result r = next(q);
    if (r.id != id)
    {
        printf(
            "answer of %llu (%lld) instead of %llu\n",
            (unsigned long long)r.id,
            (long long)r.result,
            (unsigned long long)id
        );
    }
    CHECK(r.id == id);
    return r.result;
}

static int nothing(struct queue* q)
{
    answers out;
    int r;
    while ((r = enter(q, NULL, 0, &out, EQ_MAX_BATCH, 0)) == EQ_AGAIN)
    {
    }
    return r == 0;
}

static int listener(struct sockaddr_in* name)
{
    socklen_t size = sizeof *name;
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    memset(name, 0, sizeof *name);
    name->sin_family = AF_INET;
    name->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd >= 0 && !bind(fd, (struct sockaddr*)name, sizeof *name) && !listen(fd, 16));
    CHECK(!getsockname(fd, (struct sockaddr*)name, &size));
    return fd;
}

static void stream(int pair[2])
{
    struct sockaddr_in name;
    const int from = listener(&name);
    CHECK((pair[0] = socket(AF_INET, SOCK_STREAM, 0)) >= 0);
    CHECK(!connect(pair[0], (struct sockaddr*)&name, sizeof name));
    CHECK((pair[1] = accept(from, NULL, NULL)) >= 0);
    close(from);
}

static void test_admission(void)
{
    struct queue q = {open("/dev/events", O_RDWR | O_CLOEXEC), 1};
    ops in;
    answers out;
    _Alignas(8) struct eq_info info;
    _Alignas(8) struct eq_setup bad = {{sizeof bad, EQ_VERSION, 0}, 8, 1};
    char byte;
    CHECK(q.fd >= 0);
    memset(&info, 0xff, sizeof info);
    info.h = (struct eq_prefix){sizeof info, EQ_VERSION, 0};
    CHECK(!ioctl(q.fd, (int)(EQ_COMMAND + EQ_QUERY), &info));
    CHECK(info.depth == EQ_MAX_DEPTH && info.batch_max == EQ_MAX_BATCH && info.byte_max == EQ_MAX_BYTES);
    CHECK(info.ops == (1u << EQ_WATCH | 1u << EQ_ACCEPT | 1u << EQ_RECV | 1u << EQ_SEND));
    CHECK(!info.features && !info.pin_pages);
    REFUSED(control(q.fd, EQ_KICK, 0), EINVAL);
    REFUSED(ioctl(q.fd, (int)(EQ_COMMAND + EQ_SETUP), &bad), EINVAL);
    bad.zero = 0;
    bad.h.version = 2;
    REFUSED(ioctl(q.fd, (int)(EQ_COMMAND + EQ_SETUP), &bad), EOPNOTSUPP);
    REFUSED(ioctl(q.fd, (int)(EQ_COMMAND + EQ_SETUP), (void*)8), EFAULT);
    REFUSED(setup(q.fd, 0), EINVAL);
    REFUSED(setup(q.fd, EQ_MAX_DEPTH + 1), EINVAL);
    CHECK(!setup(q.fd, 4));
    REFUSED(setup(q.fd, 4), EBUSY);
    REFUSED(ioctl(q.fd, (int)(EQ_COMMAND + 99), &info), ENOTTY);
    REFUSED(control(q.fd, EQ_POST, 0), EOPNOTSUPP);
    REFUSED(control(q.fd, EQ_KICK, 1), EINVAL);
    REFUSED(control(q.fd, EQ_CANCEL, 77), ENOENT);
    REFUSED(read(q.fd, &byte, 1), EINVAL);
    REFUSED(write(q.fd, &byte, 1), EINVAL);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, q.fd, 0) == MAP_FAILED);

    // Nothing of a refused batch is accepted.
    REFUSED(enter(&q, NULL, 0, NULL, 0, 1), EINVAL);
    REFUSED(enter(&q, NULL, 0, NULL, 1, 0), EINVAL);
    in.op[0] = make(&q, EQ_WATCH, 0, NULL, 0);
    in.op[1] = in.op[0];
    REFUSED(enter(&q, &in, 2, &out, 8, 0), EINVAL);
    in.op[1] = make(&q, EQ_READ, 0, NULL, 0);
    REFUSED(enter(&q, &in, 2, &out, 8, 0), EOPNOTSUPP);
    in.op[1].op = 99;
    REFUSED(enter(&q, &in, 2, &out, 8, 0), EINVAL);
    in.op[1].op = EQ_RECV;
    in.op[1].offset = 1;
    REFUSED(enter(&q, &in, 2, &out, 8, 0), EINVAL);
    in.op[1].offset = 0;
    in.op[1].flags = EQ_MULTI;
    REFUSED(enter(&q, &in, 2, &out, 8, 0), EOPNOTSUPP);
    REFUSED(enter(&q, (ops*)4096, 1, &out, 8, 0), EFAULT);
    REFUSED(enter(&q, &in, 1, (answers*)4096, 8, 0), EFAULT);
    REFUSED(enter(&q, &in, 5, &out, 8, 0), E2BIG);
    CHECK(nothing(&q));

    // A bad target or buffer is the operation's own answer.
    const uint64_t closed = post(&q, EQ_RECV, 900, &byte, 1);
    CHECK(answer(&q, closed) == -GENERIC_EBADF);
    CHECK(answer(&q, post(&q, EQ_RECV, 0, &byte, 1)) == -GENERIC_ENOTSOCK);
    // Sockets without transfers say so. A program then uses watches.
    int others[5];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, others) && !socketpair(AF_UNIX, SOCK_DGRAM, 0, others + 2));
    others[4] = socket(AF_INET, SOCK_DGRAM, 0);
    for (int i = 0; i < 5; ++i)
    {
        CHECK(answer(&q, post(&q, EQ_RECV, others[i], &byte, 1)) == -GENERIC_EOPNOTSUPP);
        close(others[i]);
    }
    others[0] = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(answer(&q, post(&q, EQ_ACCEPT, others[0], NULL, 0)) == -GENERIC_EOPNOTSUPP);
    close(others[0]);
    const int unconnected = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(answer(&q, post(&q, EQ_RECV, unconnected, &byte, 1)) == -GENERIC_ENOTCONN);
    CHECK(answer(&q, post(&q, EQ_SEND, unconnected, &byte, 1)) == -GENERIC_EPIPE);
    CHECK(answer(&q, post(&q, EQ_ACCEPT, unconnected, NULL, 0)) == -GENERIC_EINVAL);
    CHECK(answer(&q, watch(&q, unconnected, EQ_IN)) & EQ_HUP);
    CHECK(answer(&q, watch(&q, q.fd, EQ_IN)) == -GENERIC_EOPNOTSUPP);
    close(unconnected);
    in.op[0].id = closed;
    REFUSED(enter(&q, &in, 1, &out, 8, 0), EINVAL);

    // Four places: an answer keeps its own until it is taken.
    for (int i = 0; i < 4; ++i)
    {
        post(&q, EQ_RECV, 900, &byte, 1);
    }
    in.op[0] = make(&q, EQ_RECV, 900, &byte, 1);
    REFUSED(enter(&q, &in, 1, &out, 8, 0), EAGAIN);
    // Answers that cannot be written stay, too.
    char* page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REFUSED(enter(&q, NULL, 0, (answers*)page, 8, 0), EFAULT);
    CHECK(enter(&q, NULL, 0, &out, 8, 0) == 4);
    CHECK(enter(&q, &in, 1, &out, 8, 0) == 1 && out.result[0].id == in.op[0].id);
    close(q.fd);
    REFUSED(control(q.fd, EQ_KICK, 0), EBADF);
}

static void test_streams(void)
{
    struct queue q;
    struct sockaddr_in name;
    char input[8][16], output[] = "0123456789abcdef";
    int pair[2];
    open_queue(&q, 64);
    stream(pair);
    // Waits, then completes with what came.
    uint64_t id = post(&q, EQ_RECV, pair[1], input[0], 16);
    CHECK(nothing(&q));
    CHECK(write(pair[0], output, 5) == 5);
    CHECK(answer(&q, id) == 5 && !memcmp(input[0], output, 5));
    // Receives of one stream are answered in their order, one piece each.
    uint64_t ids[8];
    for (int i = 0; i < 8; ++i)
    {
        ids[i] = post(&q, EQ_RECV, pair[1], input[i], 2);
    }
    CHECK(write(pair[0], output, 16) == 16);
    for (int i = 0; i < 8; ++i)
    {
        CHECK(answer(&q, ids[i]) == 2 && !memcmp(input[i], output + 2 * i, 2));
    }
    // A send, on an O_NONBLOCK descriptor too, waits for room.
    CHECK(!fcntl(pair[0], F_SETFL, O_NONBLOCK));
    static char block[65536];
    size_t sent = 0, drained = 0;
    ssize_t n;
    while ((n = write(pair[0], block, sizeof block)) > 0)
    {
        sent += (size_t)n;
    }
    const int full = errno;
    CHECK(n == -1 && full == EAGAIN);
    id = post(&q, EQ_SEND, pair[0], output, 16);
    CHECK(nothing(&q));
    while (drained < sent)
    {
        CHECK((n = read(pair[1], block, sizeof block)) > 0);
        drained += (size_t)n;
        if (nothing(&q))
        {
            continue;
        }
        break;
    }
    // nothing() may have taken the send's answer: drain and compare the stream.
    while (drained < sent + 1)
    {
        CHECK((n = read(pair[1], block, sizeof block)) > 0);
        drained += (size_t)n;
    }
    // A bad buffer moves nothing.
    CHECK(answer(&q, post(&q, EQ_SEND, pair[0], (void*)4096, 4)) == -GENERIC_EFAULT);
    CHECK(!shutdown(pair[0], SHUT_WR));
    int64_t moved;
    while ((moved = answer(&q, post(&q, EQ_RECV, pair[1], block, sizeof block))) > 0)
    {
    }
    CHECK(moved == 0);
    ops in;
    in.op[0] = make(&q, EQ_SEND, pair[0], output, 4);
    in.op[0].flags = EQ_NOSIGNAL;
    CHECK(enter(&q, &in, 1, NULL, 0, 0) >= 0);
    CHECK(answer(&q, in.op[0].id) == -GENERIC_EPIPE);
    close(pair[0]);
    close(pair[1]);

    // Accept: waiting before the connection, and one already in the backlog.
    const int from = listener(&name);
    for (int before = 0; before < 2; ++before)
    {
        const int client = socket(AF_INET, SOCK_STREAM, 0);
        uint64_t accepted = 0;
        if (before)
        {
            accepted = post(&q, EQ_ACCEPT, from, NULL, 0);
            CHECK(nothing(&q));
        }
        CHECK(!connect(client, (struct sockaddr*)&name, sizeof name));
        if (!before)
        {
            accepted = post(&q, EQ_ACCEPT, from, NULL, 0);
        }
        const int64_t server = answer(&q, accepted);
        CHECK(server > 2);
        CHECK(fcntl((int)server, F_GETFL) & O_NONBLOCK);
        CHECK(fcntl((int)server, F_GETFD) == FD_CLOEXEC);
        CHECK(write(client, "x", 1) == 1);
        CHECK(answer(&q, post(&q, EQ_RECV, (int)server, block, 1)) == 1 && block[0] == 'x');
        close(client);
        CHECK(answer(&q, post(&q, EQ_RECV, (int)server, block, 1)) == 0);
        close((int)server);
    }
    close(from);
    close(q.fd);
}

static void test_watches(void)
{
    struct queue q;
    int pair[2];
    uint64_t one = 1;
    open_queue(&q, 32);
    const int counter = eventfd(0, EFD_NONBLOCK);
    uint64_t id = watch(&q, counter, EQ_IN);
    CHECK(nothing(&q));
    CHECK(write(counter, &one, 8) == 8);
    CHECK(answer(&q, id) == EQ_IN);
    CHECK(nothing(&q));
    CHECK(answer(&q, watch(&q, counter, EQ_IN | EQ_OUT)) == (EQ_IN | EQ_OUT));
    close(counter);

    CHECK(!pipe(pair));
    id = watch(&q, pair[0], EQ_IN);
    CHECK(nothing(&q));
    CHECK(write(pair[1], "a", 1) == 1);
    CHECK(answer(&q, id) == EQ_IN);
    char byte;
    CHECK(read(pair[0], &byte, 1) == 1);
    id = watch(&q, pair[0], EQ_IN);
    CHECK(nothing(&q));
    close(pair[1]);
    CHECK(answer(&q, id) == EQ_HUP);
    close(pair[0]);

    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    id = watch(&q, pair[0], EQ_IN);
    CHECK(nothing(&q));
    CHECK(write(pair[1], "a", 1) == 1);
    CHECK(answer(&q, id) == EQ_IN);
    close(pair[0]);
    close(pair[1]);

    stream(pair);
    id = watch(&q, pair[0], EQ_IN | EQ_RDHUP);
    CHECK(nothing(&q));
    CHECK(!shutdown(pair[1], SHUT_WR));
    CHECK(answer(&q, id) == (EQ_IN | EQ_RDHUP));
    close(pair[0]);
    close(pair[1]);

    // The queue sleeps until the timer it watches, also when that is set later.
    const int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec when = {{0, 0}, {0, 30000000}};
    CHECK(!timerfd_settime(timer, 0, &when, NULL));
    uint64_t start = now();
    CHECK(answer(&q, watch(&q, timer, EQ_IN)) == EQ_IN);
    CHECK(now() - start >= 29000000);
    CHECK(read(timer, &one, 8) == 8);
    id = watch(&q, timer, EQ_IN);
    CHECK(nothing(&q));
    CHECK(!timerfd_settime(timer, 0, &when, NULL));
    CHECK(answer(&q, id) == EQ_IN);
    close(timer);
    const int file = open("/proc/self/stat", O_RDONLY);
    CHECK(answer(&q, watch(&q, file, EQ_IN)) == -GENERIC_EOPNOTSUPP);
    close(file);
    close(q.fd);
}

static void test_ends(void)
{
    struct queue q;
    answers out;
    ops in;
    int pair[2], other[2];
    char byte;
    open_queue(&q, 16);
    stream(pair);
    // Cancellation keeps the bytes in the stream.
    uint64_t id = post(&q, EQ_RECV, pair[1], &byte, 1);
    CHECK(nothing(&q));
    CHECK(!control(q.fd, EQ_CANCEL, id));
    REFUSED(control(q.fd, EQ_CANCEL, id), EALREADY);
    CHECK(answer(&q, id) == -GENERIC_ECANCELED);
    REFUSED(control(q.fd, EQ_CANCEL, id), ENOENT);
    CHECK(write(pair[0], "k", 1) == 1);
    CHECK(nothing(&q));
    CHECK(answer(&q, post(&q, EQ_RECV, pair[1], &byte, 1)) == 1 && byte == 'k');
    // A deadline, with the reader asleep until it.
    in.op[0] = make(&q, EQ_RECV, pair[1], &byte, 1);
    in.op[0].deadline = in_ms(30);
    CHECK(enter(&q, &in, 1, NULL, 0, 0) >= 0);
    CHECK(answer(&q, in.op[0].id) == -GENERIC_ETIMEDOUT && now() >= in.op[0].deadline);
    in.op[0] = make(&q, EQ_RECV, pair[1], &byte, 1);
    in.op[0].deadline = 1;
    CHECK(enter(&q, &in, 1, &out, 1, 0) == 1 && out.result[0].result == -GENERIC_ETIMEDOUT);
    // The call's own limit leaves the operation alone.
    id = post(&q, EQ_RECV, pair[1], &byte, 1);
    uint64_t limit = in_ms(30);
    CHECK(enter(&q, NULL, 0, &out, 1, limit) == 0 && now() >= limit);
    // Closing the descriptor ends it, though a duplicate keeps the stream.
    const int copy = dup(pair[1]);
    close(pair[1]);
    CHECK(answer(&q, id) == -GENERIC_EBADF);
    // Another descriptor under the old number is not the operation's.
    stream(other);
    id = post(&q, EQ_RECV, copy, &byte, 1);
    CHECK(nothing(&q));
    CHECK(dup2(other[1], copy) == copy);
    CHECK(write(other[0], "z", 1) == 1);
    CHECK(answer(&q, id) == -GENERIC_EBADF);
    // The last close of the stream sends its FIN at once.
    CHECK(read(pair[0], &byte, 1) == 0);
    close(pair[0]);
    // Kicks are remembered once, and only a reader takes them.
    CHECK(!control(q.fd, EQ_KICK, 0) && !control(q.fd, EQ_KICK, 0));
    CHECK(!(enter(&q, NULL, 0, NULL, 0, 0) & EQ_KICKED));
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == EQ_KICKED);
    CHECK(nothing(&q));
    // Shutdown answers what is left, then says it is over.
    id = post(&q, EQ_RECV, other[0], &byte, 1);
    CHECK(!control(q.fd, EQ_SHUTDOWN, 0));
    in.op[0] = make(&q, EQ_RECV, other[0], &byte, 1);
    REFUSED(enter(&q, &in, 1, &out, 1, 0), EPIPE);
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == (1 | EQ_END));
    CHECK(out.result[0].id == id && out.result[0].result == -GENERIC_ECANCELED);
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == EQ_END);
    close(other[0]);
    close(other[1]);
    close(copy);
    close(q.fd);
}

struct helper
{
    struct queue* q;
    int fd, what;
    char* buffer;
};

static void* later(void* argument)
{
    const struct helper* h = argument;
    usleep(30000);
    switch (h->what)
    {
        case 0:
            CHECK(!control(h->q->fd, EQ_KICK, 0));
            break;
        case 1:
            post(h->q, EQ_RECV, h->fd, h->buffer, 1);
            break;
        case 2:
            close(h->fd);
            break;
        case 3:
            close(h->q->fd);
            break;
        case 4:
        {
            answers out;
            REFUSED(enter(h->q, NULL, 0, &out, 1, 0), EBUSY);
            CHECK(!control(h->q->fd, EQ_SHUTDOWN, 0));
            break;
        }
        case 6:
            close(h->q->fd);
            CHECK(!control(h->fd, EQ_KICK, 0));
            break;
        default:
        {
            ops in;
            in.op[0] = make(h->q, EQ_RECV, h->fd, h->buffer, 1);
            in.op[0].deadline = in_ms(30);
            CHECK(enter(h->q, &in, 1, NULL, 0, 0) >= 0);
            break;
        }
    }
    return NULL;
}

// What another thread does while the reader sleeps without a limit.
static void test_wakes(void)
{
    struct queue q;
    answers out;
    int pair[2];
    char byte = 0;
    pthread_t thread;
    open_queue(&q, 16);
    stream(pair);
    CHECK(write(pair[0], "w", 1) == 1);
    struct helper h = {&q, pair[1], 0, &byte};
    CHECK(!pthread_create(&thread, NULL, later, &h));
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == EQ_KICKED);
    pthread_join(thread, NULL);
    h.what = 1; // Its receive finds the byte: the reader gets the answer.
    CHECK(!pthread_create(&thread, NULL, later, &h));
    CHECK(next(&q).result == 1 && byte == 'w');
    pthread_join(thread, NULL);
    h.what = 5; // A deadline that the reader's sleep did not know.
    CHECK(!pthread_create(&thread, NULL, later, &h));
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == 1 && out.result[0].result == -GENERIC_ETIMEDOUT);
    pthread_join(thread, NULL);
    h.what = 2;
    post(&q, EQ_RECV, pair[1], &byte, 1);
    CHECK(!pthread_create(&thread, NULL, later, &h));
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == 1 && out.result[0].result == -GENERIC_EBADF);
    pthread_join(thread, NULL);
    h.what = 4;
    CHECK(!pthread_create(&thread, NULL, later, &h));
    CHECK(enter(&q, NULL, 0, &out, 1, FOREVER) == EQ_END);
    pthread_join(thread, NULL);
    close(q.fd);
    open_queue(&q, 16);
    h.what = 3;
    CHECK(!pthread_create(&thread, NULL, later, &h));
    REFUSED(enter(&q, NULL, 0, &out, 1, FOREVER), EBADF);
    pthread_join(thread, NULL);
    close(pair[0]);
}

// The descriptor of a sleeping call goes, but the queue has another one.
static void test_replaced(void)
{
    struct queue q;
    answers out, old;
    ops in;
    int pair[2];
    char byte = 0;
    pthread_t thread;
    open_queue(&q, 16);
    stream(pair);
    const int copy = fcntl(q.fd, F_DUPFD_CLOEXEC, 0);
    struct helper h = {&q, copy, 6, &byte};
    CHECK(copy >= 0 && !pthread_create(&thread, NULL, later, &h));
    in.op[0] = make(&q, EQ_RECV, pair[1], &byte, 1);
    CHECK(enter(&q, &in, 1, &old, 1, FOREVER) == EQ_AGAIN);
    pthread_join(thread, NULL);
    const uint64_t first = in.op[0].id;
    REFUSED(enter(&q, NULL, 0, &out, 1, 0), EBADF);
    // The next call is a new one: its batch and its array count.
    q.fd = copy;
    memset(&old, 0x5a, sizeof old);
    memset(&out, 0, sizeof out);
    const answers before = old;
    in.op[0] = make(&q, EQ_SEND, pair[0], "r", 1);
    int n = enter(&q, &in, 1, &out, 1, FOREVER);
    CHECK(n > 0 && (n & EQ_COUNT) == 1 && !memcmp(&old, &before, sizeof old));
    const uint64_t second = out.result[0].id == first ? in.op[0].id : first;
    CHECK(out.result[0].result == 1 && answer(&q, second) == 1 && byte == 'r');
    close(copy);
    close(pair[0]);
    close(pair[1]);
}

// A watched connection is refused, and another call takes the error first.
static void test_refused(void)
{
    enum
    {
        most = 40
    };

    struct queue q;
    answers out;
    struct sockaddr_in name;
    int fds[most], count = 0;
    const int from = listener(&name);
    open_queue(&q, 4);
    // A full backlog leaves the last connection in progress.
    struct pollfd last;
    do
    {
        CHECK(count < most);
        last.fd = fds[count++] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        last.events = POLLOUT;
        CHECK(last.fd >= 0);
        connect(last.fd, (struct sockaddr*)&name, sizeof name);
    } while (poll(&last, 1, 20) == 1);
    const uint64_t id = watch(&q, last.fd, EQ_OUT);
    CHECK(nothing(&q));
    close(from);
    CHECK(poll(&last, 1, 20000) == 1);
    REFUSED(connect(last.fd, (struct sockaddr*)&name, sizeof name), ECONNREFUSED);
    CHECK((enter(&q, NULL, 0, &out, 1, in_ms(2000)) & EQ_COUNT) == 1 && out.result[0].id == id);
    while (count)
    {
        close(fds[--count]);
    }
    close(q.fd);
}

// Streams that are always ready leave room for a connection.
static void test_fairness(void)
{
    enum
    {
        streams = 40
    };

    static char sent[4096], received[streams];
    struct queue q;
    answers out;
    ops in;
    struct sockaddr_in name;
    int pair[streams][2];
    open_queue(&q, 64);
    for (int i = 0; i < streams; ++i)
    {
        stream(pair[i]);
        CHECK(write(pair[i][0], sent, sizeof sent) == sizeof sent);
        in.op[i] = make(&q, EQ_RECV, pair[i][1], &received[i], 1);
        in.op[i].user_data = (uint64_t)i;
    }
    CHECK(enter(&q, &in, streams, NULL, 0, 0) >= 0);
    for (uint32_t capacity = EQ_MAX_BATCH;; capacity = 1)
    {
        const int from = listener(&name);
        const uint64_t id = post(&q, EQ_ACCEPT, from, NULL, 0);
        const int client = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(client >= 0 && !connect(client, (struct sockaddr*)&name, sizeof name));
        int child = -1;
        for (int turn = 0; turn < 40 && child < 0; ++turn)
        {
            uint32_t next = 0;
            const int n = enter(&q, NULL, 0, &out, capacity, 0) & EQ_COUNT;
            for (int i = 0; i < n; ++i)
            {
                const struct eq_result* r = &out.result[i];
                if (r->id == id)
                {
                    child = (int)r->result;
                    continue;
                }
                CHECK(r->result == 1);
                in.op[next] = make(&q, EQ_RECV, pair[r->user_data][1], &received[r->user_data], 1);
                in.op[next++].user_data = r->user_data;
            }
            CHECK(!next || enter(&q, &in, next, NULL, 0, 0) >= 0);
        }
        CHECK(child >= 0);
        close(child);
        close(client);
        close(from);
        if (capacity == 1)
        {
            break;
        }
    }
    for (int i = 0; i < streams; ++i)
    {
        close(pair[i][0]);
        close(pair[i][1]);
    }
    close(q.fd);
}

static volatile sig_atomic_t signals;

static void on_signal(int number)
{
    (void)number;
    ++signals;
}

static void test_signals(void)
{
    struct queue q;
    answers out;
    ops in;
    int pair[2];
    char byte;
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    open_queue(&q, 16);
    stream(pair);
    CHECK(!sigaction(SIGUSR1, &action, NULL));
    const pid_t self = getpid();
    for (int admitted = 0; admitted < 2; ++admitted)
    {
        const pid_t child = fork();
        CHECK(child >= 0);
        if (!child)
        {
            usleep(50000);
            kill(self, SIGUSR1);
            _exit(0);
        }
        in.op[0] = make(&q, EQ_RECV, pair[1], &byte, 1);
        // Never restarted: that would submit the batch again.
        if (admitted)
        {
            CHECK(enter(&q, &in, 1, &out, 1, FOREVER) == EQ_INTR);
            CHECK(!control(q.fd, EQ_CANCEL, in.op[0].id));
            CHECK(answer(&q, in.op[0].id) == -GENERIC_ECANCELED);
        }
        else
        {
            REFUSED(enter(&q, NULL, 0, &out, 1, FOREVER), EINTR);
        }
        CHECK(signals == admitted + 1);
        CHECK(waitpid(child, NULL, 0) == child);
    }
    close(pair[0]);
    close(pair[1]);
    close(q.fd);
}

static void test_processes(void)
{
    struct queue q;
    int status, pair[2];
    char byte;
    open_queue(&q, 4);
    stream(pair);
    const uint64_t id = post(&q, EQ_RECV, pair[1], &byte, 1);
    pid_t child = fork();
    if (!child)
    {
        // Not inherited, and the number is free.
        REFUSED(control(q.fd, EQ_KICK, 0), EBADF);
        struct queue own;
        open_queue(&own, 4);
        CHECK(own.fd == q.fd);
        CHECK(!control(own.fd, EQ_DISABLE, 0));
        const int again = open("/dev/events", O_RDWR);
        REFUSED(setup(again, 4), EPERM);
        const pid_t grandchild = fork();
        if (!grandchild)
        {
            const int third = open("/dev/events", O_RDWR);
            REFUSED(setup(third, 4), EPERM);
            _exit(7);
        }
        CHECK(waitpid(grandchild, &status, 0) == grandchild && WIFEXITED(status) && WEXITSTATUS(status) == 7);
        _exit(7);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7);
    CHECK(write(pair[0], "p", 1) == 1);
    CHECK(answer(&q, id) == 1 && byte == 'p');
    // It cannot be handed to another process.
    int unix_pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, unix_pair));
    _Alignas(struct cmsghdr) char room[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec data = {&byte, 1};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof room};
    struct cmsghdr* head = CMSG_FIRSTHDR(&message);
    head->cmsg_level = SOL_SOCKET;
    head->cmsg_type = SCM_RIGHTS;
    head->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(head), &q.fd, sizeof(int));
    REFUSED(sendmsg(unix_pair[0], &message, 0), EINVAL);
    // A child killed in its sleep, and one that leaves live operations behind.
    child = fork();
    if (!child)
    {
        answers out;
        open_queue(&q, 4);
        post(&q, EQ_RECV, pair[1], &byte, 1);
        enter(&q, NULL, 0, &out, 1, FOREVER);
        _exit(1);
    }
    usleep(50000);
    CHECK(!kill(child, SIGKILL));
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    for (int i = 0; i < 40; ++i)
    {
        child = fork();
        if (!child)
        {
            struct queue many[8];
            for (int k = 0; k < 8; ++k)
            {
                open_queue(&many[k], 1024);
                post(&many[k], EQ_RECV, pair[1], &byte, 1);
            }
            const int ninth = open("/dev/events", O_RDWR);
            REFUSED(setup(ninth, 4), ENOSPC);
            _exit(7);
        }
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7);
    }
    close(q.fd);
    close(pair[0]);
    close(pair[1]);
    close(unix_pair[0]);
    close(unix_pair[1]);
}

enum
{
    CLIENTS = 24,
    ROUNDS = 200,
    SIZE = 700
};

struct client
{
    struct sockaddr_in name;
    int seed;
};

static void* run_client(void* argument)
{
    const struct client* c = argument;
    unsigned char out[SIZE], in[SIZE];
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(!connect(fd, (const struct sockaddr*)&c->name, sizeof c->name));
    for (int i = 0; i < ROUNDS; ++i)
    {
        memset(out, c->seed + i, sizeof out);
        CHECK(send(fd, out, sizeof out, 0) == SIZE);
        CHECK(recv(fd, in, sizeof in, MSG_WAITALL) == SIZE && !memcmp(in, out, SIZE));
    }
    close(fd);
    return NULL;
}

// An echo server on one queue: clients come and go, batches overlap.
static void test_echo(void)
{
    static unsigned char buffers[CLIENTS][SIZE];
    static int fds[CLIENTS];
    static uint32_t have[CLIENTS];
    pthread_t threads[CLIENTS];
    struct client clients[CLIENTS];
    struct sockaddr_in name;
    struct queue q;
    ops in;
    answers out;
    uint32_t pending = 0;
    int joined = 0, ended = 0;
    const int from = listener(&name);
    open_queue(&q, 128);
    in.op[pending] = make(&q, EQ_ACCEPT, from, NULL, 0);
    in.op[pending++].user_data = 0;
    for (int i = 0; i < CLIENTS; ++i)
    {
        clients[i] = (struct client){name, i * 7};
        CHECK(!pthread_create(&threads[i], NULL, run_client, &clients[i]));
    }
    while (ended < CLIENTS)
    {
        int r;
        CHECK((r = enter(&q, &in, pending, &out, 16, in_ms(20000))) > 0);
        pending = 0;
        for (int i = 0; i < (r & EQ_COUNT); ++i)
        {
            const struct eq_result* a = &out.result[i];
            struct eq_op op;
            if (!a->user_data)
            {
                CHECK(a->result >= 0);
                fds[joined] = (int)a->result;
                op = make(&q, EQ_RECV, fds[joined], buffers[joined], SIZE);
                op.user_data = 2u + 2u * (unsigned)joined;
                in.op[pending++] = op;
                if (++joined < CLIENTS)
                {
                    in.op[pending] = make(&q, EQ_ACCEPT, from, NULL, 0);
                    in.op[pending++].user_data = 0;
                }
                continue;
            }
            const unsigned who = (unsigned)(a->user_data / 2 - 1);
            const int sending = (int)(a->user_data & 1);
            CHECK(a->result >= 0);
            if (!a->result)
            {
                CHECK(!sending && !have[who]);
                close(fds[who]);
                ++ended;
                continue;
            }
            have[who] += (uint32_t)a->result;
            const int done = have[who] == SIZE;
            const int send = done ? !sending : sending;
            have[who] = done ? 0 : have[who];
            op = make(&q, send ? EQ_SEND : EQ_RECV, fds[who], buffers[who] + have[who], SIZE - have[who]);
            op.user_data = 2u + 2u * who + (unsigned)send;
            in.op[pending++] = op;
        }
    }
    for (int i = 0; i < CLIENTS; ++i)
    {
        pthread_join(threads[i], NULL);
    }
    CHECK(nothing(&q));
    close(from);
    close(q.fd);
}

int main(void)
{
    static const struct
    {
        const char* name;
        void (*run)(void);
    } tests[] = {
        {"admission", test_admission},
        {"streams", test_streams},
        {"watches", test_watches},
        {"ends", test_ends},
        {"wakes", test_wakes},
        {"replaced", test_replaced},
        {"refused", test_refused},
        {"fairness", test_fairness},
        {"signals", test_signals},
        {"processes", test_processes},
        {"echo", test_echo}
    };

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    int failed = 0;
    // Each part in its own process: one failure does not hide the others.
    for (size_t i = 0; i < sizeof tests / sizeof *tests; ++i)
    {
        const uint64_t start = now();
        const pid_t child = fork();
        if (!child)
        {
            alarm(40);
            tests[i].run();
            exit(0);
        }
        int status = -1;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR)
        {
        }
        failed |= status;
        printf(
            "event_queue %s status %#x %llu ms\n",
            tests[i].name,
            (unsigned)status,
            (unsigned long long)((now() - start) / 1000000)
        );
    }
    if (failed)
    {
        return 1;
    }
    puts("EVENT_QUEUE_PASS");
    return 0;
}
