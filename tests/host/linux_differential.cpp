// Compare the same x86_64 syscall records in Linux and the hosted Linux dispatcher.
// All host paths are relative to the runner's private temporary directory.
#include "linux_differential.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
using Word = unsigned long;

struct Step
{
    std::string_view name;
    int arg{};
    int flags{};
    int options{};
};

using Sequence = std::vector<Step>;

struct Field
{
    std::string_view name;
    long value;
    bool operator==(const Field&) const = default;
};

using Observation = std::vector<Field>;

void require(bool ok, const char* message)
{
    if (!ok)
    {
        std::fprintf(stderr, "Linux comparison fixture failed: %s\n", message);
        std::exit(1);
    }
}

struct Side
{
    const LinuxModel* model;
    alignas(16) char host[16384];
    char* memory;
    Word base;
    Word arena{};
    std::function<void(Side&)> cleanup;
    int a = -1, b = -1, alias = -1, ep = -1, file = -1;

    explicit Side(const LinuxModel* m)
        : model(m)
        , memory(m ? static_cast<char*>(m->memory) : host)
        , base(m ? m->base : reinterpret_cast<Word>(host))
    {
    }

    template <class... Args>
    long call(long number, Args... args) const
    {
        std::array<Word, 6> words{static_cast<Word>(args)...};
        if (model)
        {
            return model->call(number, words);
        }
        long result = ::syscall(number, words[0], words[1], words[2], words[3], words[4], words[5]);
        return result == -1 ? -errno : result;
    }

    template <class T>
    Word put(size_t offset, T value) const
    {
        std::memcpy(memory + offset, &value, sizeof(value));
        return base + offset;
    }

    template <class T>
    T get(size_t offset) const
    {
        T value;
        std::memcpy(&value, memory + offset, sizeof(value));
        return value;
    }

    Word path(const char* name, size_t at = 0) const
    {
        std::strcpy(memory + at, name);
        return base + at;
    }

    long close(int& fd)
    {
        const long result = call(SYS_close, fd);
        fd = -1;
        return result;
    }

    ~Side()
    {
        if (cleanup)
        {
            cleanup(*this);
        }
        for (int fd : {ep, alias, b, a, file})
        {
            if (fd >= 0)
            {
                require(call(SYS_close, fd) == 0, "close");
            }
        }
    }

    void poll(Observation& out, int fd, short events = POLLIN | POLLOUT) const
    {
        auto addr = put(512, pollfd{fd, events, 0});
        out.push_back({"poll", call(SYS_poll, addr, 1, 0)});
        out.push_back({"revents", get<pollfd>(512).revents});
    }

    void pending(Observation& out, int fd) const
    {
        out.push_back({"FIONREAD", call(SYS_ioctl, fd, FIONREAD, put(512, -1))});
        out.push_back({"unread", get<int>(512)});
    }

    long watch(int op, int fd, unsigned events) const
    {
        return call(SYS_epoll_ctl, ep, op, fd, put(512, epoll_event{events, {.u64 = 0x123456789abcdef0}}));
    }

    void wait(Observation& out) const
    {
        long n = call(SYS_epoll_wait, ep, base + 512, 1, 0);
        out.push_back({"epoll_wait", n});
        if (n == 1)
        {
            const auto event = get<epoll_event>(512);
            out.push_back({"events", event.events});
            out.push_back({"data", static_cast<long>(event.data.u64)});
        }
    }

    void payload(Observation& out, long n) const
    {
        // Compare every returned byte, including reads across writes.
        for (long i = 0; i < n; ++i)
        {
            out.push_back({"byte", memory[1024 + i]});
        }
    }

    void fill(int n, int pattern) const
    {
        for (int i = 0; i < n; ++i)
        {
            memory[1024 + i] = static_cast<char>((pattern + i * 31) % 251);
        }
    }
};

struct Failure
{
    size_t index{};
    std::string_view key;
    long host{}, model{};
};

template <class Setup, class Run>
void compare(const LinuxModel& model, const char* group, Sequence steps, Setup setup, Run run, unsigned mode = 0)
{
    auto replay = [&](const Sequence& seq) -> Failure
    {
        Side linux_host(nullptr), kernel(&model);
        setup(linux_host);
        setup(kernel);
        for (size_t i = 0; i < seq.size(); ++i)
        {
            const auto h = run(linux_host, seq[i]);
            const auto k = run(kernel, seq[i]);
            const auto [x, y] = std::mismatch(h.begin(), h.end(), k.begin(), k.end());
            if (x != h.end() && y != k.end())
            {
                return {i, x->name, x->value, y->value};
            }
            if (h.size() != k.size())
            {
                return {i, "output length", long(h.size()), long(k.size())};
            }
        }
        return {};
    };
    auto failure = replay(steps);
    if (failure.key.empty())
    {
        return;
    }
    steps.resize(failure.index + 1);
    // Delete to a fixed point, retaining the failing operation and observation.
    for (size_t i = 0; i + 1 < steps.size();)
    {
        auto candidate = steps;
        candidate.erase(candidate.begin() + i);
        auto next = replay(candidate);
        if (next.key == failure.key && next.index + 1 == candidate.size())
        {
            steps = std::move(candidate);
            failure = next;
            i = 0;
        }
        else
        {
            ++i;
        }
    }
    std::fprintf(stderr, "%s (epoll flags %#x):", group, mode);
    for (auto s : steps)
    {
        std::fprintf(stderr, " %.*s(%d,%d,%d)", int(s.name.size()), s.name.data(), s.arg, s.flags, s.options);
    }
    std::fprintf(
        stderr,
        " -> %.*s Linux %ld, model %ld\n",
        int(failure.key.size()),
        failure.key.data(),
        failure.host,
        failure.model
    );
    std::exit(1);
}

struct Random
{
    std::mt19937 engine;

    unsigned operator()(unsigned n)
    {
        return engine() % n;
    }

    template <class T>
    T pick(std::initializer_list<T> list)
    {
        return list.begin()[(*this)(list.size())];
    }
};

void pipe_case(
    const LinuxModel& model,
    const char* name,
    bool fifo,
    unsigned mode,
    Sequence seq,
    bool writer = false,
    bool splice = false
)
{
    auto setup = [=](Side& s)
    {
        if (fifo)
        {
            auto path = s.path("fifo");
            require(s.call(SYS_mknodat, AT_FDCWD, path, S_IFIFO | 0600, 0) == 0, "mkfifo");
            s.a = s.call(SYS_openat, AT_FDCWD, path, O_RDONLY | O_NONBLOCK);
            s.b = s.call(SYS_openat, AT_FDCWD, path, O_WRONLY | O_NONBLOCK);
            require(!s.call(SYS_unlinkat, AT_FDCWD, path, 0), "unlink FIFO");
        }
        else
        {
            require(s.call(SYS_pipe2, s.base, O_NONBLOCK) == 0, "pipe2");
            s.a = s.get<int>(0);
            s.b = s.get<int>(4);
        }
        s.ep = s.call(SYS_epoll_create1, 0);
        require(s.a >= 0 && s.b >= 0 && s.ep >= 0 && s.call(SYS_fcntl, s.a, F_SETPIPE_SZ, 8192) == 8192, "pipe ends");
        require(!s.watch(EPOLL_CTL_ADD, writer ? s.b : s.a, (writer ? EPOLLOUT : EPOLLIN) | mode), "watch pipe");
        if (splice)
        {
            // Use distinct files. Linux can retain page references in the
            // pipe while this kernel's documented splice path copies bytes.
            s.alias = s.call(SYS_memfd_create, s.path("input"), 0);
            s.file = s.call(SYS_memfd_create, s.path("output"), 0);
            s.fill(64, 31);
            require(s.file >= 0 && s.alias >= 0 && s.call(SYS_write, s.alias, s.base + 1024, 64) == 64, "splice file");
        }
    };
    auto run = [=](Side& s, Step op)
    {
        Observation out;
        int n = op.arg;
        long r = 0;
        if (op.name == "write")
        {
            s.fill(n, op.flags);
            r = s.call(SYS_write, s.b, s.base + 1024, n);
        }
        else if (op.name == "read")
        {
            r = s.call(SYS_read, s.a, s.base + 1024, n);
        }
        else if (op.name == "readv" || op.name == "writev")
        {
            bool read = op.name == "readv";
            s.fill(n, op.flags);
            const size_t split = n / 2;
            s.put(0, iovec{reinterpret_cast<void*>(s.base + 1024), split});
            s.put(16, iovec{reinterpret_cast<void*>(s.base + 1024 + split), size_t(n) - split});
            r = s.call(read ? SYS_readv : SYS_writev, read ? s.a : s.b, s.base, 2);
        }
        else if (op.name == "in" || op.name == "out")
        {
            const bool in = op.name == "in";
            const Word offset = s.put(64, long(op.flags));
            r = s.call(
                SYS_splice,
                in ? s.alias : s.a,
                in ? offset : 0,
                in ? s.b : s.file,
                in ? 0 : offset,
                n,
                SPLICE_F_NONBLOCK | op.options
            );
            out.push_back({op.name, r});
            out.push_back({"offset", s.get<long>(64)});
            out.push_back({"file position", s.call(SYS_lseek, s.file, 0, SEEK_CUR)});
        }
        else if (op.name == "nonblock")
        {
            int copy = s.call(SYS_dup, s.b);
            out.push_back({"FIONBIO", s.call(SYS_ioctl, copy, FIONBIO, s.put(0, n))});
            out.push_back({"shared nonblock", s.call(SYS_fcntl, s.b, F_GETFL) & O_NONBLOCK});
            require(!s.call(SYS_fcntl, copy, F_SETFL, O_NONBLOCK), "restore NONBLOCK");
            r = s.close(copy);
        }
        else if (op.name == "size")
        {
            r = s.call(SYS_fcntl, s.a, F_SETPIPE_SZ, n);
        }
        else if (op.name == "close")
        {
            r = s.close(n ? s.b : s.a);
        }
        else if (op.name == "mod")
        {
            r = s.watch(EPOLL_CTL_MOD, writer ? s.b : s.a, (writer ? EPOLLOUT : EPOLLIN) | mode);
        }
        else if (op.name == "wait")
        {
            s.wait(out);
        }
        out.push_back({op.name, r});
        if (op.name == "read" || op.name == "readv")
        {
            s.payload(out, r);
        }
        if (splice)
        {
            auto bytes = s.call(SYS_pread64, s.file, s.base + 1024, 128, 0);
            out.push_back({"file size", bytes});
            s.payload(out, bytes);
        }
        s.poll(out, s.a);
        s.poll(out, s.b);
        int fd = s.a >= 0 ? s.a : s.b;
        s.pending(out, fd);
        out.push_back({"capacity", s.call(SYS_fcntl, fd, F_GETPIPE_SZ)});
        s.poll(out, s.ep, POLLIN);
        return out;
    };
    compare(model, name, std::move(seq), setup, run, mode);
}

void fifo_open_case(const LinuxModel& model, unsigned mode, Sequence seq, const char* name = "FIFO reconnect")
{
    auto setup = [=](Side& s)
    {
        require(!s.call(SYS_mknodat, AT_FDCWD, s.path("rendezvous"), S_IFIFO | 0600, 0), "FIFO creation");
        s.cleanup = [](Side& side)
        { require(!side.call(SYS_unlinkat, AT_FDCWD, side.path("rendezvous"), 0), "FIFO cleanup"); };
        s.ep = s.call(SYS_epoll_create1, 0);
        s.a = s.call(SYS_openat, AT_FDCWD, s.path("rendezvous"), O_RDONLY | O_NONBLOCK);
        require(s.ep >= 0 && s.a >= 0 && !s.watch(EPOLL_CTL_ADD, s.a, EPOLLIN | mode), "FIFO reader");
    };
    auto run = [=](Side& s, Step op)
    {
        Observation out;
        if (op.name == "connect" && (s.b < 0 || s.alias < 0))
        {
            int fd = s.call(SYS_openat, AT_FDCWD, s.path("rendezvous"), O_WRONLY | O_NONBLOCK);
            out.push_back({"open", fd < 0 ? fd : 0});
            if (fd >= 0 && s.b < 0)
            {
                s.b = fd;
            }
            else if (fd >= 0)
            {
                s.alias = fd;
            }
        }
        if (op.name == "disconnect")
        {
            out.push_back({"close", s.close(s.alias >= 0 ? s.alias : s.b)});
        }
        if (op.name == "wait")
        {
            s.wait(out);
        }
        if (op.name == "mod")
        {
            out.push_back({"mod", s.watch(EPOLL_CTL_MOD, s.a, EPOLLIN | mode)});
        }
        if (op.name == "write")
        {
            out.push_back({"write", s.call(SYS_write, s.b, s.put(0, op.arg), 4)});
        }
        if (op.name == "read")
        {
            long n = s.call(SYS_read, s.a, s.base + 1024, op.arg);
            out.push_back({"read", n});
            s.payload(out, n);
        }
        s.poll(out, s.a);
        s.pending(out, s.a);
        s.poll(out, s.ep, POLLIN);
        return out;
    };
    compare(model, name, std::move(seq), setup, run, mode);
}

void pipes(const LinuxModel& model, unsigned count)
{
    fifo_open_case(model, EPOLLET, {{"connect"}, {"write", 42}, {"wait"}, {"connect"}}, "extra FIFO writer opens");
    fifo_open_case(
        model,
        EPOLLET,
        {{"connect"}, {"connect"}, {"write", 42}, {"wait"}, {"disconnect"}},
        "extra FIFO writer closes"
    );
    pipe_case(model, "writability after shrink", false, 0, {{"write", 3}, {"size", 4096}});
    pipe_case(model, "large write at a partial tail", false, 0, {{"write", 1}, {"write", 8192}});
    pipe_case(model, "large write merges its remainder", true, 0, {{"write", 3}, {"write", 8193}});
    pipe_case(model, "partial read holds slot", false, 0, {{"write", 8192}, {"read", 1}});
    pipe_case(model, "multi-page read", false, 0, {{"write", 8192}, {"read", 8192}});
    pipe_case(model, "failed write repeats read edge", false, EPOLLET, {{"write", 8192}, {"wait"}, {"write", 3}});
    pipe_case(model, "read while already writable", false, EPOLLET, {{"wait"}, {"writev", 2}, {"readv", 4095}}, true);
    pipe_case(
        model,
        "shrink below occupied slots",
        false,
        0,
        {{"write", 4095}, {"write", 2}, {"read", 1}, {"size", 4096}}
    );
    pipe_case(
        model,
        "atomic write after partial drain",
        true,
        0,
        {{"size", 4096}, {"write", 4096}, {"read", 1}, {"write", 1}}
    );
    pipe_case(model, "splice needs a new slot", false, 0, {{"size", 4096}, {"write", 1}, {"in", 1}}, true, true);
    Random rng{std::mt19937(0xa601)};
    for (bool fifo : {false, true})
    {
        for (unsigned mode : {0u, unsigned(EPOLLET), unsigned(EPOLLONESHOT)})
        {
            for (unsigned i = 0; i < count; ++i)
            {
                Sequence seq;
                for (int j = 0; j < 12; ++j)
                {
                    int length = rng.pick({0, 1, 3, 255, 4095, 4096, 4097, 8192, 8193});
                    switch (rng(8))
                    {
                        case 0:
                            seq.push_back({"size", rng.pick({0, 1, 4096, 4097, 8192})});
                            break;
                        case 1:
                            seq.push_back({"mod"});
                            break;
                        case 2:
                            seq.push_back({"wait"});
                            break;
                        case 3:
                        case 4:
                            seq.push_back({"read", length});
                            break;
                        default:
                            seq.push_back({"write", length, j});
                            break;
                    }
                }
                seq.push_back({"close", int(rng(2))});
                seq.push_back({"wait"});
                seq.push_back({"read", 4096});
                seq.push_back({"write", 1});
                seq.push_back({"wait"});
                pipe_case(model, fifo ? "fifo" : "pipe", fifo, mode, std::move(seq));
            }
        }
    }
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq{{"nonblock", int(rng(2))}, {"wait"}};
        for (int j = 0; j < 12; ++j)
        {
            switch (rng(6))
            {
                case 0:
                    seq.push_back({"in", rng.pick({1, 7, 32}), int(rng(20)), rng.pick({0, 1, 4})});
                    break;
                case 1:
                    seq.push_back({"out", rng.pick({1, 9, 32}), int(rng(20))});
                    break;
                case 2:
                    seq.push_back({"writev", rng.pick({2, 4095, 4096, 4097, 8192}), j});
                    break;
                case 3:
                    seq.push_back({"readv", rng.pick({2, 4095, 8192})});
                    break;
                case 4:
                    seq.push_back({"mod"});
                    break;
                default:
                    seq.push_back({"wait"});
                    break;
            }
        }
        // Splice completion deliberately announces writable space. Test
        // writer edges separately with ordinary vector reads and writes.
        pipe_case(model, "splice", false, rng.pick({0u, unsigned(EPOLLONESHOT)}), seq, true, true);
        std::erase_if(seq, [](Step step) { return step.name == "in" || step.name == "out"; });
        pipe_case(model, "vector writer edge", false, EPOLLET, std::move(seq), true);
    }
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq{{"wait"}, {"read", 1}, {"connect"}};
        if (rng(2))
        {
            seq.push_back({"write", 42});
        }
        seq.insert(seq.end(), {{"disconnect"}, {"wait"}, {"connect"}});
        for (int j = 0; j < 8; ++j)
        {
            seq.push_back({rng.pick({"connect", "disconnect", "wait", "mod", "read", "write"}), int(rng(6) + 1)});
        }
        fifo_open_case(model, rng.pick({0u, unsigned(EPOLLET), unsigned(EPOLLONESHOT)}), std::move(seq));
    }
    std::printf("PASS pipes and FIFOs %u sequences\n", count * 9);
}

void socket_case(const LinuxModel& model, const char* name, int type, bool pass, Sequence seq)
{
    auto setup = [=](Side& s)
    {
        require(!s.call(SYS_socketpair, AF_UNIX, type | SOCK_NONBLOCK, 0, s.base), "socketpair");
        s.a = s.get<int>(0);
        s.b = s.get<int>(4);
        s.file = s.call(SYS_eventfd2, 7, EFD_NONBLOCK);
        require(s.file >= 0, "rights source");
        if (pass)
        {
            require(!s.call(SYS_setsockopt, s.b, SOL_SOCKET, SO_PASSCRED, s.put(0, 1), 4), "passcred");
        }
    };
    auto run = [](Side& s, Step op)
    {
        Observation out;
        const int n = op.arg;
        long r;
        if (op.name == "shutdown")
        {
            r = s.call(SYS_shutdown, op.flags ? s.b : s.a, n);
        }
        else if (op.name == "send" || op.name == "write")
        {
            s.fill(n, n);
            r = op.name == "send" ? s.call(SYS_sendto, s.a, s.base + 1024, n, MSG_NOSIGNAL, 0, 0)
                                  : s.call(SYS_write, s.a, s.base + 1024, n);
        }
        else
        {
            bool send = op.name == "rights";
            constexpr size_t ctrl = 256;
            msghdr msg{};
            msg.msg_iov =
                reinterpret_cast<iovec*>(s.put(128, iovec{reinterpret_cast<void*>(s.base + 1024), size_t(n)}));
            msg.msg_iovlen = 1;
            msg.msg_control = reinterpret_cast<void*>(s.base + ctrl);
            msg.msg_controllen = send ? CMSG_SPACE(sizeof(int)) : size_t(op.flags & 255);
            std::memset(s.memory + ctrl, 0, 128);
            if (send)
            {
                s.fill(n, 17);
                s.put(ctrl, cmsghdr{CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS});
                s.put(ctrl + CMSG_LEN(0), s.file);
                r = s.call(SYS_sendmsg, s.a, s.put(0, msg), MSG_NOSIGNAL);
            }
            else
            {
                const auto flags = op.options;
                r = s.call(SYS_recvmsg, s.b, s.put(0, msg), flags);
                out.push_back({"recvmsg", r});
                if (r >= 0)
                {
                    s.payload(out, std::min(r, long(n)));
                    msg = s.get<msghdr>(0);
                    out.push_back({"msg_flags", msg.msg_flags});
                    out.push_back({"msg_controllen", long(msg.msg_controllen)});
                    msg.msg_control = s.memory + ctrl;
                    for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
                    {
                        out.push_back({"type", c->cmsg_type});
                        out.push_back({"level", c->cmsg_level});
                        out.push_back({"length", long(c->cmsg_len)});
                        if (c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(sizeof(int)))
                        {
                            int fd;
                            std::memcpy(&fd, CMSG_DATA(c), sizeof(fd));
                            out.push_back({"descriptor flags", s.call(SYS_fcntl, fd, F_GETFD)});
                            s.poll(out, fd);
                            out.push_back({"close right", s.close(fd)});
                        }
                        if (c->cmsg_type == SCM_CREDENTIALS)
                        {
                            const ucred self{
                                int(s.call(SYS_getpid)),
                                unsigned(s.call(SYS_getuid)),
                                unsigned(s.call(SYS_getgid))
                            };
                            out.push_back(
                                {"credentials", !std::memcmp(CMSG_DATA(c), &self, c->cmsg_len - CMSG_LEN(0))}
                            );
                        }
                    }
                }
            }
        }
        out.push_back({op.name, r});
        s.poll(out, s.a);
        s.poll(out, s.b);
        s.pending(out, s.b);
        return out;
    };
    compare(model, name, std::move(seq), setup, run);
}

// Keep address allocation local to each side. Abstract addresses can contain
// embedded NULs. Compare autobind shape and reuse the returned bytes verbatim.
void socket_names(const LinuxModel& model, unsigned count)
{
    constexpr int stream = SOCK_STREAM | SOCK_NONBLOCK;
    Side probe(nullptr);
    probe.a = probe.call(SYS_socket, AF_UNIX, stream, 0);
    if (probe.a == -EPERM
        || probe.call(SYS_bind, probe.a, probe.put(0, sa_family_t(AF_UNIX)), sizeof(sa_family_t)) == -EPERM)
    {
        std::puts("SKIP AF_UNIX bind, abstract names and backlog (host policy)");
        return;
    }
    Random rng{std::mt19937(0xa62a)};
    for (unsigned i = 0; i < count; ++i)
    {
        bool automatic = i % 2;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const auto pid = ::getpid();
        std::memcpy(addr.sun_path + 1, &pid, sizeof(pid));
        addr.sun_path[6] = 'x';
        const int length = automatic ? sizeof(sa_family_t) : sizeof(sa_family_t) + rng.pick({7, 17, 108});
        auto setup = [](Side& s)
        {
            s.a = s.call(SYS_socket, AF_UNIX, stream, 0);
            s.b = s.call(SYS_socket, AF_UNIX, stream, 0);
            require(s.a >= 0 && s.b >= 0, "local sockets");
        };
        auto run = [=](Side& s, Step op)
        {
            Observation out;
            if (op.name == "bind")
            {
                out.push_back({"bind", s.call(SYS_bind, s.a, s.put(0, addr), length)});
            }
            if (op.name == "listen")
            {
                out.push_back({"listen", s.call(SYS_listen, s.a, op.arg)});
            }
            if (op.name == "connect")
            {
                auto len = s.put(256, socklen_t(sizeof(addr)));
                require(!s.call(SYS_getsockname, s.a, s.base, len), "listener name");
                out.push_back({"connect", s.call(SYS_connect, s.b, s.base, s.get<socklen_t>(256))});
            }
            if (op.name == "accept")
            {
                int fd = s.call(SYS_accept4, s.a, 0, 0, SOCK_NONBLOCK);
                out.push_back({"accept", fd < 0 ? fd : s.close(fd)});
            }
            const auto capacity = op.name == "name" ? op.arg : int(sizeof(addr));
            std::memset(s.memory, 0, sizeof(addr));
            auto len = s.put(256, socklen_t(capacity));
            out.push_back({"getsockname", s.call(SYS_getsockname, s.a, s.base, len)});
            out.push_back({"address length", s.get<socklen_t>(256)});
            for (int j = 0; j < capacity; ++j)
            {
                char c = s.memory[j];
                if (automatic && j >= 3 && j < 8)
                {
                    out.push_back({"autobind digit", (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')});
                }
                else
                {
                    out.push_back({"address byte", c});
                }
            }
            s.poll(out, s.a, POLLIN);
            return out;
        };
        // One pending client is common to all supported backlog sizes.
        Sequence seq{
            {"bind"},
            {"name", rng.pick({0, 1, 2, 3, 7, 8, 110})},
            {"listen", rng.pick({0, 1, 2, 16})},
            {"connect"},
            {"name", rng.pick({2, 3, 5, 8, 110})},
            {"accept"},
            {"accept"}
        };
        compare(model, automatic ? "autobind" : "abstract", std::move(seq), setup, run);
    }
    std::printf("PASS UNIX names and listeners %u sequences\n", count);
}

void sockets(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa602)};
    socket_case(
        model,
        "peek rights after plain bytes",
        SOCK_STREAM,
        false,
        {{"write", 3}, {"rights", 8}, {"receive", 1, 24, MSG_PEEK}}
    );
    socket_case(
        model,
        "peek preserves rights for receive",
        SOCK_STREAM,
        false,
        {{"write", 3}, {"rights", 8}, {"receive", 1, 24, MSG_PEEK}, {"receive", 11, 24}}
    );
    Side probe(nullptr);
    require(!probe.call(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, probe.base), "probe socketpair");
    probe.a = probe.get<int>(0);
    probe.b = probe.get<int>(4);
    bool passcred = probe.call(SYS_setsockopt, probe.b, SOL_SOCKET, SO_PASSCRED, probe.put(0, 1), 4) != -EPERM;
    bool sendto = probe.call(SYS_sendto, probe.a, probe.base, 1, MSG_NOSIGNAL, 0, 0) != -EPERM;
    bool shutdown = probe.call(SYS_shutdown, probe.b, SHUT_WR) != -EPERM;
    if (!passcred || !sendto || !shutdown)
    {
        std::printf(
            "Host AF_UNIX permissions: SO_PASSCRED=%d sendto=%d shutdown=%d (1 enabled, 0 skipped)\n",
            passcred,
            sendto,
            shutdown
        );
    }
    for (int type : {SOCK_STREAM, SOCK_DGRAM})
    {
        for (bool pass : {false, true})
        {
            if (!pass || passcred)
            {
                for (unsigned i = 0; i < count; ++i)
                {
                    Sequence seq;
                    for (int j = 0; j < 7; ++j)
                    {
                        int n = rng.pick({1, 3, 8});
                        int flags = (rng(2) ? MSG_PEEK : 0) | (rng(2) ? MSG_CMSG_CLOEXEC : 0)
                                    | (type == SOCK_DGRAM && rng(2) ? MSG_TRUNC : 0);
                        switch (rng(6))
                        {
                            case 0:
                                if (shutdown)
                                {
                                    seq.push_back({"shutdown", int(rng(3)), int(rng(2))});
                                    break;
                                }
                                [[fallthrough]];
                            case 1:
                                seq.push_back({"rights", n});
                                break;
                            case 2:
                                seq.push_back({sendto ? "send" : "write", n});
                                break;
                            default:
                                seq.push_back({"receive", n, rng.pick({0, 16, 20, 24, 32, 64}), flags});
                                break;
                        }
                    }
                    socket_case(
                        model,
                        type == SOCK_STREAM ? (pass ? "stream+cred" : "stream") : (pass ? "dgram+cred" : "dgram"),
                        type,
                        pass,
                        std::move(seq)
                    );
                }
            }
        }
    }
    std::printf("PASS UNIX socket pairs %u sequences\n", count * (passcred ? 4 : 2));
}

int spawn(Side& s, Child mode = Child::inherit)
{
    if (s.model)
    {
        return s.model->child(s.a, s.alias, mode);
    }
    const auto first = std::to_string(s.a), second = std::to_string(s.alias);
    int child = ::fork();
    require(child >= 0, "fork");
    if (!child)
    {
        if (mode == Child::exec)
        {
            ::execl("/proc/self/exe", "equiv", "--child", first.c_str(), second.c_str(), nullptr);
            ::_exit(127);
        }
        int changes = 0;
        if (mode == Child::group || mode == Child::session)
        {
            changes = (mode == Child::group ? ::setpgid(0, 0) : ::setsid()) >= 0 ? 4 : 0;
            if (::getpgid(0) == ::getpid())
            {
                changes += 8;
            }
            if (::getsid(0) == ::getpid())
            {
                changes += 16;
            }
        }
        ::_exit(linux_child_status(s.a, s.alias) + changes);
    }
    // Synchronize before testing nonblocking waits.
    siginfo_t info{};
    require(!::waitid(P_PID, child, &info, WEXITED | WNOWAIT) && info.si_status != 127, "child rendezvous");
    return child;
}

void reap(Side& s, Observation& out, int child)
{
    auto result = s.call(SYS_wait4, child, s.put(512, -1), WNOHANG, 0);
    out.push_back({"wait4", result == child ? 1 : result});
    out.push_back({"exit status", s.get<int>(512)});
}

void event_case(const LinuxModel& model, const char* name, std::string_view kind, unsigned mode, Sequence seq)
{
    auto setup = [=](Side& s)
    {
        if (kind == "eventfd")
        {
            s.a = s.call(SYS_eventfd2, 0, EFD_NONBLOCK | EFD_CLOEXEC);
        }
        if (kind == "timerfd")
        {
            s.a = s.call(SYS_timerfd_create, CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        }
        if (kind == "signalfd")
        {
            s.a = s.call(SYS_signalfd4, -1, s.put(0, 1UL << (SIGUSR1 - 1)), 8, SFD_NONBLOCK | SFD_CLOEXEC);
        }
        if (kind == "inotify")
        {
            s.a = s.call(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC);
            require(s.call(SYS_inotify_add_watch, s.a, s.path("."), IN_CREATE | IN_DELETE) > 0, "inotify watch");
        }
        s.ep = s.call(SYS_epoll_create1, EPOLL_CLOEXEC);
        s.alias = s.call(SYS_dup, s.a);
        require(s.a >= 0 && s.alias >= 0 && !s.watch(EPOLL_CTL_ADD, s.a, EPOLLIN | mode), "event setup");
    };
    auto run = [=](Side& s, Step op)
    {
        Observation out;
        int fd = s.alias;
        if (op.name == "wait")
        {
            s.wait(out);
        }
        if (op.name == "mod")
        {
            out.push_back({"mod", s.watch(EPOLL_CTL_MOD, s.a, EPOLLIN | mode)});
        }
        if (op.name == "close")
        {
            out.push_back({"close", s.close(s.a)});
        }
        if (op.name == "fork")
        {
            reap(s, out, spawn(s));
        }
        if (op.name == "read")
        {
            long n = s.call(SYS_read, fd, s.base + 1024, op.arg);
            out.push_back({"read", n});
            s.payload(out, n);
        }
        if (op.name == "produce")
        {
            if (kind == "eventfd")
            {
                out.push_back({"write", s.call(SYS_write, fd, s.put(0, Word(op.arg)), op.flags)});
            }
            if (kind == "timerfd")
            {
                itimerspec spec{};
                spec.it_value.tv_nsec = op.arg;
                auto result = s.call(SYS_timerfd_settime, fd, TFD_TIMER_ABSTIME, s.put(0, spec), 0);
                out.push_back({"settime", result});
                if (!s.model && !result && op.arg)
                {
                    pollfd p{fd, POLLIN, 0};
                    require(::poll(&p, 1, 500) == 1, "timer expiry");
                }
            }
            if (kind == "signalfd")
            {
                auto result = s.call(SYS_signalfd4, fd, s.put(0, Word(op.arg)), 8, SFD_NONBLOCK);
                out.push_back({"replace mask", result == fd ? 1 : result});
            }
            if (kind == "inotify")
            {
                out.push_back({"mkdir", s.call(SYS_mkdirat, AT_FDCWD, s.path("notify"), 0700)});
                out.push_back({"rmdir", s.call(SYS_unlinkat, AT_FDCWD, s.path("notify"), AT_REMOVEDIR)});
            }
        }
        out.push_back({"fd flags", s.call(SYS_fcntl, fd, F_GETFD)});
        s.poll(out, fd);
        s.poll(out, s.ep, POLLIN);
        if (kind == "inotify")
        {
            s.pending(out, fd);
        }
        return out;
    };
    compare(model, name, std::move(seq), setup, run, mode);
}

void events(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa603)};
    event_case(
        model,
        "zero write repeats eventfd read edge",
        "eventfd",
        EPOLLET,
        {{"produce", 2, 8}, {"wait"}, {"produce", 0, 8}}
    );
    event_case(model, "oversize eventfd write", "eventfd", 0, {{"produce", 2, 16}});
    for (auto kind : {"eventfd", "timerfd", "signalfd", "inotify"})
    {
        for (unsigned i = 0; i < count; ++i)
        {
            Sequence seq;
            for (int j = 0; j < 9; ++j)
            {
                if (j == 4)
                {
                    seq.push_back({"fork"});
                }
                if (j == 6)
                {
                    seq.push_back({"close"});
                }
                switch (rng(6))
                {
                    case 0:
                    case 1:
                        seq.push_back({"wait"});
                        break;
                    case 2:
                        seq.push_back({"mod"});
                        break;
                    case 3:
                        seq.push_back({"read", rng.pick({1, 8, 16, 31, 32, 128})});
                        break;
                    default:
                        seq.push_back({"produce", rng.pick({0, 1, 2, -1}), rng.pick({7, 8, 8, 16})});
                        break;
                }
            }
            event_case(model, kind, kind, rng.pick({0u, unsigned(EPOLLET), unsigned(EPOLLONESHOT)}), std::move(seq));
        }
    }
    std::printf("PASS event descriptors %u sequences\n", count * 4);
}

void path_case(const LinuxModel& model, const char* name, Sequence seq)
{
    auto setup = [](Side& s)
    {
        s.cleanup = [](Side& side)
        {
            for (auto file : {"a", "b", "loop", "sticky/c"})
            {
                side.call(SYS_unlinkat, AT_FDCWD, side.path(file), 0);
            }
            side.call(SYS_unlinkat, AT_FDCWD, side.path("sticky"), AT_REMOVEDIR);
        };
        s.file = s.call(SYS_openat, AT_FDCWD, s.path("a"), O_CREAT | O_EXCL | O_RDWR, 0600);
        require(s.file >= 0 && s.call(SYS_write, s.file, s.put(8, 42), 4) == 4, "open file");
        require(!s.call(SYS_symlinkat, s.path("loop"), AT_FDCWD, s.path("loop", 64)), "symlink loop");
        require(!s.call(SYS_mkdirat, AT_FDCWD, s.path("sticky"), 01700), "sticky directory");
        s.a = s.call(SYS_openat, AT_FDCWD, s.path("."), O_DIRECTORY | O_RDONLY);
        require(s.a >= 0, "open cwd");
    };
    auto run = [](Side& s, Step op)
    {
        static const std::string long_name(256, 'x');
        const char* names[] = {"a", "b", "a/", "b/", "loop", "sticky", "sticky/", "", long_name.c_str(), "sticky/c"};
        auto path = s.path(names[op.arg]);
        auto dest = s.path(names[op.flags], 320);
        long r;
        if (op.name == "rename")
        {
            r = s.call(SYS_renameat2, s.a, path, s.a, dest, op.options);
        }
        else if (op.name == "link")
        {
            r = s.call(SYS_linkat, s.a, path, s.a, dest, op.options);
        }
        else if (op.name == "unlink")
        {
            r = s.call(SYS_unlinkat, s.a, path, op.options);
        }
        else if (op.name == "stat")
        {
            r = s.call(
                SYS_newfstatat,
                op.options == 1   ? s.file
                : op.options == 2 ? -777
                                  : s.a,
                path,
                s.base + 1024,
                op.flags ? AT_SYMLINK_NOFOLLOW : 0
            );
        }
        else if (op.name == "access")
        {
            r = s.call(SYS_faccessat2, s.a, path, op.options, 0);
        }
        else if (op.name == "chmod")
        {
            r = s.call(SYS_fchmod, s.file, op.options);
        }
        else
        {
            int fd = s.call(SYS_openat, s.a, path, op.options, 0600);
            r = fd < 0 ? fd : s.close(fd);
        }
        Observation out{{op.name, r}};
        for (auto file : {"a", "b", "sticky", "sticky/c", ""})
        {
            const long status = *file ? s.call(SYS_newfstatat, s.a, s.path(file), s.base + 1024, AT_SYMLINK_NOFOLLOW)
                                      : s.call(SYS_fstat, s.file, s.base + 1024);
            out.push_back({*file ? file : "fstat", status});
            if (!status)
            {
                const auto info = s.get<struct stat>(1024);
                out.push_back({"links", long(info.st_nlink)});
                out.push_back({"mode", info.st_mode});
                if (S_ISREG(info.st_mode))
                {
                    out.push_back({"size", info.st_size});
                }
            }
        }
        out.push_back({"pread", s.call(SYS_pread64, s.file, s.base + 1024, 4, 0)});
        out.push_back({"data", s.get<int>(1024)});
        return out;
    };
    compare(model, name, std::move(seq), setup, run);
}

void paths(const LinuxModel& model, unsigned count)
{
    path_case(model, "noreplace before slash", {{"rename", 0, 2, RENAME_NOREPLACE}});
    path_case(model, "link missing slash target", {{"link", 0, 3}});
    path_case(model, "link existing slash target", {{"link", 0, 2}});
    Random rng{std::mt19937(0xa604)};
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq;
        for (int j = 0; j < 16; ++j)
        {
            const int a = rng.pick({0, 1, 2, 3, 9}), b = rng.pick({0, 1, 2, 3, 9});
            switch (rng(8))
            {
                case 0:
                case 1:
                    seq.push_back({"rename", a, b, rng.pick({0, int(RENAME_NOREPLACE), 8})});
                    break;
                case 2:
                    seq.push_back({"link", a, b, rng.pick({0, AT_SYMLINK_FOLLOW})});
                    break;
                case 3:
                    seq.push_back({"unlink", a, 0, rng.pick({0, AT_REMOVEDIR})});
                    break;
                case 4:
                    seq.push_back({"stat", int(rng(9)), int(rng(2)), int(rng(3))});
                    break;
                case 5:
                    seq.push_back(
                        {"open",
                         int(rng(9)),
                         0,
                         rng.pick({O_RDONLY, O_NOFOLLOW, O_DIRECTORY, O_TMPFILE, O_TMPFILE | O_RDWR | O_CREAT})}
                    );
                    break;
                case 6:
                    seq.push_back({"access", int(rng(7)), 0, rng.pick({X_OK, R_OK, W_OK})});
                    break;
                default:
                    seq.push_back({"chmod", 0, 0, rng.pick({0600, 0700, 0644})});
                    break;
            }
        }
        path_case(model, "paths", std::move(seq));
    }
    std::printf("PASS paths %u sequences\n", count);
}

void vm_case(const LinuxModel& model, const char* name, int flags, Sequence seq)
{
    constexpr int page = 4096;
    auto setup = [=](Side& s)
    {
        const long arena = s.call(SYS_mmap, 0, 6 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        require(arena > 0, "arena");
        s.arena = arena;
        s.cleanup = [=](Side& side) { require(!side.call(SYS_munmap, side.arena, 6 * page), "unmap arena"); };
        if (!(flags & MAP_ANONYMOUS))
        {
            s.file = s.call(SYS_memfd_create, s.path("mapping"), 0);
            require(s.file >= 0 && !s.call(SYS_ftruncate, s.file, 4 * page), "memfd");
            require(s.call(SYS_pwrite64, s.file, s.put(0, 42), 4, page - 4) == 4, "file tail");
        }
        auto start = s.arena + page;
        require(
            s.call(SYS_mmap, start, 3 * page, PROT_READ | PROT_WRITE, flags | MAP_FIXED, s.file, 0) == long(start),
            "fixed mapping"
        );
        require(!s.call(SYS_munmap, start + 3 * page, page), "arena hole");
    };
    auto run = [=](Side& s, Step op)
    {
        Word address = s.arena + page + op.arg;
        int len = op.flags;
        long r;
        if (op.name == "mprotect")
        {
            r = s.call(SYS_mprotect, address, len, op.options);
        }
        else if (op.name == "munmap")
        {
            r = s.call(SYS_munmap, address, len);
        }
        else if (op.name == "madvise")
        {
            r = s.call(SYS_madvise, address, len, op.options);
        }
        else if (op.name == "msync")
        {
            r = s.call(SYS_msync, address, len, op.options);
        }
        else if (op.name == "truncate")
        {
            r = s.call(SYS_ftruncate, s.file, len);
        }
        else
        {
            r = op.name == "mmap" ? s.call(SYS_mmap, address, len, PROT_READ, flags | MAP_FIXED_NOREPLACE, s.file, 0)
                                  : s.call(SYS_mremap, address, len, op.options, 0);
            if (r == long(address))
            {
                r = 0;
            }
        }
        Observation out{{op.name, r}};
        for (int page_index = 1; page_index <= 4; ++page_index)
        {
            out.push_back({"mapped", s.call(SYS_msync, s.arena + page_index * page, page, MS_ASYNC)});
        }
        if (s.file >= 0)
        {
            out.push_back({"fstat", s.call(SYS_fstat, s.file, s.base)});
            out.push_back({"file length", s.get<struct stat>(0).st_size});
            const auto bytes = s.call(SYS_pread64, s.file, s.base + 1024, 4, page - 4);
            out.push_back({"file tail", bytes});
            s.payload(out, bytes);
        }
        return out;
    };
    compare(model, name, std::move(seq), setup, run);
}

void vm(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa605)};
    // The hosted task has no image. Keep a stack stand-in outside each test arena.
    require(
        model.call(SYS_mmap, {0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, ~0UL, 0}) > 0,
        "stack mapping"
    );
    vm_case(model, "memfd stat after short truncate", MAP_PRIVATE, {{"truncate", 0, 1}});
    vm_case(
        model,
        "shrinking remap of a hole",
        MAP_PRIVATE | MAP_ANONYMOUS,
        {{"munmap", 8192, 4096}, {"mremap", 8192, 8192, 4096}}
    );
    vm_case(model, "same size remap of a hole", MAP_PRIVATE | MAP_ANONYMOUS, {{"mremap", 12288, 4096, 4096}});
    for (int flags : {MAP_PRIVATE | MAP_ANONYMOUS, MAP_PRIVATE, MAP_SHARED})
    {
        for (unsigned i = 0; i < count; ++i)
        {
            Sequence seq;
            for (int j = 0; j < 10; ++j)
            {
                int at = rng.pick({0, 1, 4095, 4096, 8192, 12288}), length = rng.pick({0, 1, 4095, 4096, 4097});
                if (at + length > 16384)
                {
                    length = 4096;
                }
                switch (rng(7))
                {
                    case 0:
                        seq.push_back(
                            {"mprotect", at, length, rng.pick({PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE})}
                        );
                        break;
                    case 1:
                        seq.push_back({"munmap", at, length});
                        break;
                    case 2:
                        seq.push_back({"mmap", at, std::min(length, 4096)});
                        break;
                    case 3:
                        seq.push_back({"msync", at, length, rng.pick({0, MS_SYNC, MS_INVALIDATE, MS_SYNC | MS_ASYNC})});
                        break;
                    case 4:
                        seq.push_back(
                            {"mremap", at, at <= 8192 ? rng.pick({4096, 8192}) : 4096, rng.pick({0, 4095, 4096})}
                        );
                        break;
                    case 5:
                        // A shared memfd may not lose a pinned page. Private snapshots
                        // are independent. Keep the first page for later file maps.
                        if (!(flags & MAP_ANONYMOUS))
                        {
                            seq.push_back({"truncate", 0, flags == MAP_SHARED ? 12289 + length : std::max(length, 1)});
                            break;
                        }
                        [[fallthrough]];
                    default:
                        seq.push_back({"madvise", at, length, rng.pick({MADV_NORMAL, MADV_RANDOM, MADV_WILLNEED, 99})});
                        break;
                }
            }
            seq.push_back({"munmap", 0, 16384});
            vm_case(
                model,
                flags == MAP_SHARED    ? "shared"
                : flags == MAP_PRIVATE ? "private"
                                       : "anon",
                flags,
                std::move(seq)
            );
        }
    }
    std::printf("PASS VM %u sequences\n", count * 3);
}

void process_case(const LinuxModel& model, const char* name, Sequence seq)
{
    auto setup = [](Side& s)
    {
        s.a = s.call(SYS_eventfd2, 0, EFD_CLOEXEC | EFD_NONBLOCK);
        s.alias = s.call(SYS_dup, s.a);
        require(s.alias >= 0 && !s.call(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, s.base), "descriptor limits");
        const auto original = s.get<rlimit>(0);
        s.cleanup = [original](Side& side)
        { require(!side.call(SYS_prlimit64, 0, RLIMIT_NOFILE, side.put(0, original), 0), "restore limits"); };
    };
    auto run = [](Side& s, Step op)
    {
        Observation out;
        const auto pid = s.call(SYS_getpid);
        if (op.name == "child")
        {
            auto child = spawn(s, Child(op.arg));
            const auto result = s.call(SYS_waitid, P_PID, child, s.put(0, siginfo_t{}), WEXITED | WNOHANG | WNOWAIT, 0);
            out.push_back({"waitid", result});
            auto info = s.get<siginfo_t>(0);
            out.push_back({"child", info.si_pid == child});
            out.push_back({"signal", info.si_signo});
            out.push_back({"reason", info.si_code});
            out.push_back({"status", info.si_status});
            reap(s, out, child);
            out.push_back({"reaped", s.call(SYS_wait4, child, 0, WNOHANG, 0)});
        }
        else if (op.name == "flags")
        {
            out.push_back({"setfd", s.call(SYS_fcntl, op.arg ? s.alias : s.a, F_SETFD, op.flags)});
        }
        else if (op.name == "limit")
        {
            require(!s.call(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, s.base), "read limit");
            auto limit = s.get<rlimit>(0);
            limit.rlim_cur = op.arg ? op.arg : limit.rlim_max + 1;
            out.push_back({"prlimit", s.call(SYS_prlimit64, 0, RLIMIT_NOFILE, s.put(0, limit), 0)});
            require(!s.call(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, s.base), "read back limit");
            out.push_back({"soft limit", long(s.get<rlimit>(0).rlim_cur == limit.rlim_cur)});
        }
        else if (op.name == "group" || op.name == "session")
        {
            auto call = op.name == "group" ? SYS_getpgid : SYS_getsid;
            long id = s.call(call, op.arg ? op.arg : pid);
            out.push_back({op.name, id < 0 ? id : id == s.call(call, 0)});
        }
        else if (op.name == "wait4")
        {
            out.push_back({op.name, s.call(SYS_wait4, op.arg, 0, op.flags | WNOHANG, 0)});
        }
        else
        {
            out.push_back({"waitid", s.call(SYS_waitid, op.arg, 0, s.base, op.flags | WNOHANG, 0)});
        }
        for (int fd : {s.a, s.alias})
        {
            out.push_back({"fd flags", s.call(SYS_fcntl, fd, F_GETFD)});
        }
        return out;
    };
    compare(model, name, std::move(seq), setup, run);
}

void processes(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa606)};
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq;
        for (int j = 0; j < 9; ++j)
        {
            if (j == 5)
            {
                seq.push_back({"child", int(i % 4)});
            }
            switch (rng(6))
            {
                case 0:
                    seq.push_back({"flags", int(rng(2)), int(rng(2))});
                    break;
                case 1:
                    seq.push_back({"limit", rng.pick({0, 32, 64, 128})});
                    break;
                case 2:
                    seq.push_back({"session", rng.pick({0, -1})});
                    break;
                case 3:
                    seq.push_back({"group", rng.pick({0, -1})});
                    break;
                case 4:
                    seq.push_back({"wait4", rng.pick({-1, 0, INT_MIN}), rng.pick({0, WUNTRACED, WCONTINUED, 16})});
                    break;
                default:
                    seq.push_back({"waitid", int(rng(3)), rng.pick({0, WEXITED, WSTOPPED, WEXITED | WNOWAIT})});
                    break;
            }
        }
        process_case(model, "process", std::move(seq));
    }
    std::printf("PASS process calls %u sequences\n", count);
}
} // namespace

void linux_differential(const LinuxModel& model, unsigned sequences)
{
    char sandbox[] = "linux-comparison-XXXXXX";
    require(::mkdtemp(sandbox) && !::chdir(sandbox), "private test directory");
    ::umask(0022);
    std::signal(SIGPIPE, SIG_IGN);
    pipes(model, sequences);
    sockets(model, sequences);
    socket_names(model, sequences);
    events(model, sequences);
    paths(model, sequences);
    vm(model, sequences);
    processes(model, sequences);
    require(!::chdir("..") && !::rmdir(sandbox), "remove test directory");
}

int linux_child_status(int fd, int alias)
{
    return (::fcntl(fd, F_GETFD) >= 0) + 2 * (::fcntl(alias, F_GETFD) >= 0);
}
