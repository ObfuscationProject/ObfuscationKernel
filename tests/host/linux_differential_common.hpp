#pragma once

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

namespace differential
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

inline void require(bool ok, const char* message)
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

template <class Fixture = Side, class Setup, class Run>
void compare(const LinuxModel& model, const char* group, Sequence steps, Setup setup, Run run, unsigned mode = 0)
{
    auto replay = [&](const Sequence& seq) -> Failure
    {
        Fixture linux_host(nullptr), kernel(&model);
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
    std::fprintf(stderr, "%s (mode %#x):", group, mode);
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

void files(const LinuxModel&, unsigned);
void terminals(const LinuxModel&, unsigned);
void internet(const LinuxModel&, unsigned);
void clocks(const LinuxModel&, unsigned);
} // namespace differential
