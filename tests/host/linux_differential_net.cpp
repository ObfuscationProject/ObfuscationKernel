#include "linux_differential_common.hpp"

#include <utility>

#include <netinet/in.h>
#include <netinet/tcp.h>

namespace differential
{
namespace
{
sockaddr_in loopback()
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

struct Network : Side
{
    using Side::Side;
    sockaddr_in server{}, client{};
    bool stream{}, model_only{};
    std::string queued;
    bool fin{};
    bool edge{};

    void check(Observation& out, std::string_view key, long value, long expected) const
    {
        out.push_back({key, value});
        if (model_only && value != expected)
        {
            std::fprintf(
                stderr,
                "%s model-only %.*s expected %ld, got %ld\n",
                stream ? "TCP" : "UDP",
                int(key.size()),
                key.data(),
                expected,
                value
            );
            std::exit(1);
        }
    }

    int endpoint(bool nonblocking = true) const
    {
        return call(SYS_socket, AF_INET, (stream ? SOCK_STREAM : SOCK_DGRAM) | (nonblocking ? SOCK_NONBLOCK : 0), 0);
    }

    sockaddr_in local(int fd) const
    {
        require(!call(SYS_getsockname, fd, base, put(64, socklen_t(sizeof(sockaddr_in)))), "socket name");
        auto result = get<sockaddr_in>(0);
        require(
            result.sin_port && result.sin_family == AF_INET && result.sin_addr.s_addr == loopback().sin_addr.s_addr,
            "loopback local address"
        );
        return result;
    }

    void names(Observation& out, int fd, bool other) const
    {
        for (auto call_id : {SYS_getsockname, SYS_getpeername})
        {
            const auto& expected = (call_id == SYS_getsockname) == other ? server : client;
            auto r = call(call_id, fd, base, put(64, socklen_t(sizeof(sockaddr_in))));
            check(out, call_id == SYS_getsockname ? "local" : "peer", r, 0);
            if (!r)
            {
                auto got = get<sockaddr_in>(0);
                check(out, "address size", get<socklen_t>(64), sizeof(sockaddr_in));
                check(out, "family", got.sin_family, AF_INET);
                check(out, "address", got.sin_addr.s_addr, expected.sin_addr.s_addr);
                check(out, "port matches", got.sin_port == expected.sin_port, 1);
            }
        }
    }

    void ready(int fd, short events) const
    {
        if (!model)
        {
            pollfd p{fd, events, 0};
            require(::poll(&p, 1, 1000) == 1, "loopback delivery");
        }
    }

    void option(Observation& out, int fd, int level, int key, int expected) const
    {
        auto r = call(SYS_getsockopt, fd, level, key, base, put(64, socklen_t(sizeof(int))));
        check(out, "getsockopt", r, 0);
        if (!r)
        {
            check(out, "option length", get<socklen_t>(64), sizeof(int));
            check(out, "option value", get<int>(0), expected);
        }
    }

    void open_pair(bool tcp, bool only, int backlog, bool nonblock)
    {
        stream = tcp;
        model_only = only;
        file = endpoint();
        a = endpoint(nonblock);
        require(file >= 0 && a >= 0, "loopback sockets");
        require(!call(SYS_bind, file, put(0, loopback()), sizeof(server)), "loopback bind");
        server = local(file);
        if (tcp)
        {
            require(!call(SYS_listen, file, backlog), "listen");
        }
        auto result = call(SYS_connect, a, put(0, server), sizeof(server));
        require(result == (tcp && nonblock ? -EINPROGRESS : 0), "loopback connect");
        ready(a, POLLOUT);
        Observation out;
        poll(out, a, POLLOUT);
        require(out.back().value == POLLOUT, "writable connected socket");
        option(out, a, SOL_SOCKET, SO_ERROR, 0);
        require(out.back().name == "option value" && !out.back().value, "connect SO_ERROR");
        if (!nonblock)
        {
            require(!call(SYS_fcntl, a, F_SETFL, O_NONBLOCK), "connected nonblock");
        }
        client = local(a);
        if (tcp)
        {
            ready(file, POLLIN);
            // Queue a second completed connection before the first accept.
            // Never infer an overflow result from an arbitrary timeout.
            if (backlog >= 2)
            {
                alias = endpoint();
                require(
                    alias >= 0 && call(SYS_connect, alias, put(0, server), sizeof(server)) == -EINPROGRESS,
                    "second connect"
                );
                ready(alias, POLLOUT);
            }
            b = call(SYS_accept4, file, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
            require(b >= 0, "accept");
            if (alias >= 0)
            {
                ready(file, POLLIN);
                int other = call(SYS_accept4, file, base, put(64, socklen_t(sizeof(client))), SOCK_NONBLOCK);
                auto peer = get<sockaddr_in>(0);
                require(other >= 0 && peer.sin_port == local(alias).sin_port, "backlog peer");
                close(other);
                close(alias);
            }
            require(call(SYS_accept4, file, 0, 0, SOCK_NONBLOCK) == -EAGAIN, "drain backlog");
        }
        else
        {
            b = std::exchange(file, -1);
            require(!call(SYS_connect, b, put(0, client), sizeof(client)), "datagram peer");
        }
        ep = call(SYS_epoll_create1, EPOLL_CLOEXEC);
        require(ep >= 0 && !watch(EPOLL_CTL_ADD, b, EPOLLIN | EPOLLRDHUP | EPOLLET), "edge registration");
    }

    Observation step(Step op)
    {
        Observation out;
        auto [name, n, flags, pattern] = op;

        if (name == "send")
        {
            fill(n, pattern);
            auto r = call(SYS_sendto, a, base + 1024, n, MSG_NOSIGNAL | MSG_DONTWAIT, 0, 0);
            check(out, name, r, fin ? -EPIPE : n);
            if (r > 0)
            {
                queued.append(memory + 1024, r);
                ready(b, POLLIN);
                edge = true;
            }
        }
        else if (name == "recv")
        {
            std::memset(memory + 1024, 0x5a, 64);
            auto r = call(SYS_recvfrom, b, base + 1024, n, flags, base, put(64, socklen_t(sizeof(server))));
            long copied = std::min(long(n), long(queued.size()));
            auto result = queued.empty()                   ? (fin ? 0 : -EAGAIN)
                          : !stream && (flags & MSG_TRUNC) ? long(queued.size())
                                                           : copied;
            check(out, name, r, result);
            if (r >= 0)
            {
                for (int i = 0; i < n; ++i)
                {
                    auto expected = i < copied && !(stream && (flags & MSG_TRUNC)) ? queued[i] : char(0x5a);
                    check(out, "receive bytes", memory[1024 + i], expected);
                }
                if (!stream)
                {
                    check(out, "sender length", get<socklen_t>(64), sizeof(client));
                    auto sender = get<sockaddr_in>(0);
                    check(
                        out,
                        "sender",
                        sender.sin_port == client.sin_port && sender.sin_addr.s_addr == client.sin_addr.s_addr,
                        1
                    );
                }
                if (!(flags & MSG_PEEK))
                {
                    queued.erase(0, stream ? copied : queued.size());
                }
            }
        }
        else if (name == "shutdown")
        {
            auto r = call(SYS_shutdown, a, n);
            check(out, name, r, n == SHUT_WR ? 0 : -EINVAL);
            if (!r)
            {
                fin = true;
                edge = true;
                ready(b, POLLRDHUP);
            }
        }
        else if (name == "reply")
        {
            check(out, "reply", call(SYS_sendto, b, path("r"), 1, MSG_NOSIGNAL, 0, 0), 1);
            ready(a, POLLIN);
            check(out, "reply read", call(SYS_recvfrom, a, base + 1024, 1, MSG_DONTWAIT, 0, 0), 1);
            check(out, "reply byte", memory[1024], 'r');
        }
        else if (name == "option")
        {
            int level = n == TCP_NODELAY ? IPPROTO_TCP : SOL_SOCKET;
            auto r = call(SYS_setsockopt, a, level, n, put(0, flags), sizeof(int));
            check(out, name, r, 0);
            option(out, a, level, n, !!flags);
        }
        else if (name == "edge")
        {
            wait(out);
            if (model_only)
            {
                require(out[0].value == edge, "epoll read edge");
                if (edge)
                {
                    require(out[1].value == (EPOLLIN | (fin ? int(EPOLLRDHUP) : 0)), "epoll read mask");
                }
            }
            edge = false;
        }
        else if (name == "name")
        {
            check(out, name, call(SYS_getpeername, a, base, put(64, socklen_t(n))), 0);
            check(out, "full length", get<socklen_t>(64), sizeof(server));
            if (n >= 4)
            {
                check(out, "short port", get<sockaddr_in>(0).sin_port == server.sin_port, 1);
            }
        }
        else if (name == "gone")
        {
            check(out, name, close(b), 0);
            if (stream)
            {
                ready(a, POLLIN);
                check(
                    out,
                    "receive after close",
                    call(SYS_recvfrom, a, base, 1, MSG_DONTWAIT, 0, 0),
                    queued.empty() ? 0 : -ECONNRESET
                );
                if (!queued.empty())
                {
                    check(out, "send after reset", call(SYS_sendto, a, path("q"), 1, MSG_NOSIGNAL, 0, 0), -EPIPE);
                }
            }
            else
            {
                check(out, "send after close", call(SYS_sendto, a, path("q"), 1, 0, 0, 0), 1);
                ready(a, POLLERR);
                option(out, a, SOL_SOCKET, SO_ERROR, ECONNREFUSED);
                option(out, a, SOL_SOCKET, SO_ERROR, 0);
                require(out.back().name == "option value" && !out.back().value, "connect SO_ERROR");
            }
            return out;
        }
        names(out, a, false);
        names(out, b, true);
        poll(out, a, POLLIN | POLLOUT | POLLRDHUP);
        poll(out, b, POLLIN | POLLOUT | POLLRDHUP);
        if (model_only)
        {
            const int mask = POLLOUT | ((!queued.empty() || fin) ? POLLIN : 0) | (fin ? POLLRDHUP : 0);
            check(out, "ready", out.back().value, mask);
        }
        return out;
    }
};

Observation binding(Network& s, Step op)
{
    Observation out;
    int probe = s.endpoint();
    require(probe >= 0, "bind probe");
    if (op.name == "reuse" || op.name == "listener")
    {
        for (int fd : {s.file, probe})
        {
            s.check(out, "reuse", s.call(SYS_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, s.put(0, 1), 4), 0);
        }
    }
    if (op.name == "listener")
    {
        s.check(out, "start listener", s.call(SYS_listen, s.file, 1), 0);
    }
    auto addr = s.server;
    if (op.name == "refused")
    {
        s.check(out, "connect", s.call(SYS_connect, probe, s.put(0, addr), sizeof(addr)), -EINPROGRESS);
        s.ready(probe, POLLOUT);
        s.poll(out, probe, POLLOUT);
        // A refused connect must advertise the pending error. HUP may
        // accompany it depending on the local disconnect state.
        out.back().value &= POLLOUT | POLLERR;
        if (s.model_only)
        {
            require(out.back().value == (POLLOUT | POLLERR), "refused connect poll");
        }
        s.option(out, probe, SOL_SOCKET, SO_ERROR, ECONNREFUSED);
        s.option(out, probe, SOL_SOCKET, SO_ERROR, 0);
    }
    else
    {
        int length = op.name == "short" ? op.arg : int(sizeof(addr));
        auto r = s.call(SYS_bind, probe, s.put(0, addr), length);
        s.check(out, op.name, r, op.name == "short" ? -EINVAL : op.name == "reuse" ? 0 : -EADDRINUSE);
        if (!r)
        {
            s.check(out, "reused port", s.local(probe).sin_port == s.server.sin_port, 1);
        }
        s.check(out, "unconnected", s.call(SYS_getpeername, probe, s.base, s.put(64, socklen_t(16))), -ENOTCONN);
    }
    s.close(probe);
    return out;
}

bool available(bool tcp)
{
    int fd = ::socket(AF_INET, (tcp ? SOCK_STREAM : SOCK_DGRAM) | SOCK_NONBLOCK, 0);
    auto addr = loopback();
    bool ok = fd >= 0 && !::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) && (!tcp || !::listen(fd, 1));
    // A sandbox can allow socket and bind but deny connect, sendto or shutdown.
    socklen_t length = sizeof(addr);
    int client = ok ? ::socket(AF_INET, tcp ? SOCK_STREAM : SOCK_DGRAM, 0) : -1;
    ok = client >= 0 && !::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &length)
         && !::connect(client, reinterpret_cast<sockaddr*>(&addr), length);
    int accepted = ok && tcp ? ::accept4(fd, nullptr, nullptr, SOCK_NONBLOCK) : -1;
    pollfd p{tcp ? accepted : fd, POLLIN, 0};
    char c{};
    ok = ok && (!tcp || accepted >= 0) && ::send(client, "x", 1, MSG_NOSIGNAL) == 1 && ::poll(&p, 1, 1000) == 1
         && ::recv(p.fd, &c, 1, MSG_PEEK) == 1 && (!tcp || !::shutdown(client, SHUT_WR));
    if (!ok)
    {
        require(errno == EPERM || errno == EACCES || errno == EAFNOSUPPORT || errno == ENOSYS, "loopback probe");
        std::printf("SKIP host %s loopback (%s), testing model only\n", tcp ? "TCP" : "UDP", std::strerror(errno));
    }
    if (accepted >= 0)
    {
        ::close(accepted);
    }
    if (client >= 0)
    {
        ::close(client);
    }
    if (fd >= 0)
    {
        ::close(fd);
    }
    return ok;
}

} // namespace

void internet(const LinuxModel& model, unsigned count)
{
    for (bool stream : {true, false})
    {
        bool host = available(stream);
        Random rng{std::mt19937(stream ? 0xa609 : 0xb609)};
        auto trace = [&](const char* title, Sequence seq, auto setup, auto run)
        {
            if (host)
            {
                compare<Network>(model, title, std::move(seq), setup, run);
            }
            else
            {
                Network s(&model);
                setup(s);
                for (auto op : seq)
                {
                    run(s, op);
                }
            }
        };
        auto bind_setup = [&](Network& s)
        {
            s.stream = stream;
            s.model_only = !host;
            s.file = s.endpoint();
            require(
                s.file >= 0 && !s.call(SYS_bind, s.file, s.put(0, loopback()), sizeof(sockaddr_in)),
                "reserve loopback port"
            );
            s.server = s.local(s.file);
        };
        auto run = [](Network& s, Step op) { return s.step(op); };
        trace("mutual address reuse", {{"collision"}, {"reuse"}}, bind_setup, binding);
        if (!stream)
        {
            trace(
                "UDP waitall ends at datagram",
                {{"send", 6}, {"recv", 12, MSG_WAITALL | MSG_PEEK}, {"recv", 4, MSG_WAITALL | MSG_TRUNC}},
                [&](Network& s) { s.open_pair(false, !host, 0, true); },
                run
            );
        }
        if (stream)
        {
            trace(
                "TCP half close edge",
                {{"shutdown", SHUT_WR}, {"edge"}, {"reply"}},
                [&](Network& s) { s.open_pair(true, !host, 1, true); },
                run
            );
            trace(
                "TCP peer reset",
                {{"send", 4}, {"gone"}},
                [&](Network& s) { s.open_pair(true, !host, 3, true); },
                run
            );
            trace("TCP peer EOF", {{"gone"}}, [&](Network& s) { s.open_pair(true, !host, 1, true); }, run);
            trace("listener keeps address", {{"listener"}}, bind_setup, binding);
            trace("connection refused", {{"refused"}}, bind_setup, binding);
            trace(
                "TCP discard and peek",
                {{"send", 6}, {"recv", 2, MSG_TRUNC | MSG_PEEK}, {"recv", 2, MSG_TRUNC}, {"recv", 8, MSG_WAITALL}},
                [&](Network& s) { s.open_pair(true, !host, 1, true); },
                run
            );
        }
        for (unsigned i = 0; i < count; ++i)
        {
            Sequence binds{{"collision"}, {"short", int(rng(8))}, {"reuse"}};
            trace(stream ? "TCP bind" : "UDP bind", std::move(binds), bind_setup, binding);
            Sequence seq;
            for (int j = 0; j < 3; ++j)
            {
                seq.push_back(
                    {"option",
                     rng.pick({SO_REUSEADDR, SO_KEEPALIVE, stream ? TCP_NODELAY : SO_BROADCAST}),
                     rng.pick({0, 1, 7})}
                );
                seq.push_back({"name", rng.pick({0, 2, 4, 16})});
                seq.push_back({"send", 1 + int(rng(28)), 0, int(rng(100))});
                seq.push_back({"edge"});
                seq.push_back({"edge"});
                seq.push_back(
                    {"recv",
                     1 + int(rng(14)),
                     MSG_PEEK | rng.pick({0, MSG_WAITALL + 0, MSG_TRUNC + 0, MSG_DONTWAIT + 0})}
                );
                seq.push_back(
                    {"recv", 1 + int(rng(14)), rng.pick({0, MSG_WAITALL + 0, MSG_TRUNC + 0, MSG_DONTWAIT + 0})}
                );
                seq.push_back({"recv", 32, MSG_DONTWAIT});
                seq.push_back({"recv", 1, MSG_DONTWAIT});
            }
            if (stream)
            {
                seq.insert(
                    seq.end(),
                    {{"shutdown", 3}, {"shutdown", SHUT_WR}, {"edge"}, {"recv", 1}, {"send", 1}, {"reply"}}
                );
            }
            else
            {
                seq.push_back({"gone"});
            }
            int backlog = rng.pick({0, 1, 3, 16, 128});
            trace(
                stream ? "TCP loopback" : "UDP loopback",
                std::move(seq),
                [&](Network& s) { s.open_pair(stream, !host, backlog, i % 2); },
                run
            );
        }
        std::printf("PASS %s %u %ssequences\n", stream ? "TCP" : "UDP", count * 2, host ? "" : "model-only ");
    }
}
} // namespace differential
