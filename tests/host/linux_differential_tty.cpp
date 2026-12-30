#include "linux_differential_common.hpp"

#include <termios.h>

namespace differential
{
namespace
{
constexpr int mode = O_RDWR | O_NOCTTY | O_NONBLOCK;

long open_pair(Side& s)
{
    s.a = s.call(SYS_openat, AT_FDCWD, s.path("/dev/ptmx"), mode);
    if (s.a < 0)
    {
        return s.a;
    }
    auto r = s.call(SYS_ioctl, s.a, TIOCSPTLCK, s.put(64, 0));
    if (!r)
    {
        r = s.call(SYS_ioctl, s.a, TIOCGPTN, s.base + 64);
    }
    if (r)
    {
        return r;
    }
    auto name = "/dev/pts/" + std::to_string(s.get<unsigned>(64));
    s.b = s.call(SYS_openat, AT_FDCWD, s.path(name.c_str()), mode);
    return s.b < 0 ? s.b : 0;
}

void pair_setup(Side& s)
{
    require(!open_pair(s), "open PTY pair");
}

// Linux can push a write to the line discipline asynchronously. Wait for a
// complete input line or a short raw write before sampling either queue.
void delivered(Side& s, int fd)
{
    if (!s.model)
    {
        pollfd p{fd, POLLIN, 0};
        require(::poll(&p, 1, 1000) == 1, "PTY delivery");
    }
}

void read_queue(Side& s, Observation& out, int fd)
{
    s.pending(out, fd);
    s.poll(out, fd);
    long n = s.call(SYS_read, fd, s.base + 1024, 8192);
    out.push_back({"read", n});
    s.payload(out, n);
}

Observation terminal(Side& s, Step op)
{
    Observation out;
    if (op.name == "window")
    {
        winsize size{static_cast<unsigned short>(op.arg), static_cast<unsigned short>(op.flags), 13, 27};
        out.push_back({op.name, s.call(SYS_ioctl, s.a, TIOCSWINSZ, s.put(80, size))});
    }
    else if (op.name == "hangup")
    {
        auto& end = op.arg ? s.a : s.b;
        auto live = op.arg ? s.b : s.a;
        out.push_back({op.name, s.close(end)});
        s.poll(out, live);
        out.push_back({"read after close", s.call(SYS_read, live, s.base, 1)});
        if (op.arg)
        {
            out.push_back({"write after close", s.call(SYS_write, live, s.base, 1)});
        }
        return out;
    }
    else if (op.name == "packet")
    {
        auto result = s.call(SYS_ioctl, s.a, TIOCPKT, s.put(32, 1));
        // Documented refusal on the model. Linux prefixes data with a zero.
        out.push_back({"packet policy", result == (s.model ? -ENOTTY : 0)});
        if (!s.model && !result)
        {
            require(s.call(SYS_write, s.b, s.path("x"), 1) == 1, "packet write");
            delivered(s, s.a);
            require(s.call(SYS_read, s.a, s.base, 2) == 2 && s.memory[0] == 0 && s.memory[1] == 'x', "packet data");
            require(!s.call(SYS_ioctl, s.a, TIOCPKT, s.put(32, 0)), "packet reset");
        }
    }
    else
    {
        const bool canon = op.name == "canonical" || op.name == "limit";
        const bool output = op.name == "output";
        const bool echo = op.name == "canonical" && op.arg;
        termios t{};
        t.c_cflag = B38400 | CS8 | CREAD;
        t.c_iflag = op.flags;
        t.c_oflag = output ? op.options : OPOST | ONLCR;
        t.c_lflag = canon ? ICANON : 0;
        if (echo)
        {
            t.c_lflag |= ECHO | ECHOE;
        }
        t.c_cc[VERASE] = op.name == "canonical" ? op.options : 127;
        t.c_cc[VEOF] = 4;
        t.c_cc[VMIN] = 1;
        out.push_back({"tcsets", s.call(SYS_ioctl, s.b, TCSETSF, s.put(0, t))});
        std::string data;
        if (op.name == "limit")
        {
            data = std::string(op.arg, 'j') + "\n";
        }
        else if (canon)
        {
            data = std::string("abc") + char(op.options) + "X" + (op.flags == ICRNL ? '\r' : '\n');
        }
        else if (output)
        {
            data = "a\rb\nCc\r\n~";
        }
        else
        {
            data = "A\r\n\xc2";
        }
        std::memcpy(s.memory + 1024, data.data(), data.size());
        auto n = s.call(SYS_write, output ? s.b : s.a, s.base + 1024, data.size());
        out.push_back({op.name, n});
        if (n > 0)
        {
            delivered(s, output ? s.a : s.b);
        }
        if (echo && n > 0)
        {
            delivered(s, s.a);
        }
        if (op.name == "raw")
        {
            // Change the threshold after delivery, including below-VMIN reads.
            t.c_cc[VMIN] = op.arg;
            t.c_cc[VTIME] = op.options;
            out.push_back({"tcsets raw", s.call(SYS_ioctl, s.b, TCSETS, s.put(0, t))});
        }
        if (op.name == "flush")
        {
            out.push_back({"flush", s.call(SYS_ioctl, s.b, TCFLSH, op.arg)});
        }
        read_queue(s, out, s.b);
        if ((echo || output) && n > 0)
        {
            // A transformed write may be split into multiple pushes. Compare
            // the complete record through its final byte, not the first push.
            long total = 0;
            do
            {
                delivered(s, s.a);
                auto part = s.call(SYS_read, s.a, s.base + 1024 + total, 128 - total);
                if (part <= 0)
                {
                    break;
                }
                total += part;
            } while (total < 128 && s.memory[1024 + total - 1] != (echo ? '\n' : '~'));
            out.push_back({"output length", total});
            s.payload(out, total);
        }
        read_queue(s, out, s.a);
    }
    out.push_back({"tcgets", s.call(SYS_ioctl, s.b, TCGETS, s.put(0, termios{}))});
    auto t = s.get<termios>(0);
    out.push_back({"iflag", t.c_iflag});
    out.push_back({"oflag", t.c_oflag});
    out.push_back({"lflag", t.c_lflag});
    for (int i : {VMIN, VTIME, VERASE})
    {
        out.push_back({"cc", t.c_cc[i]});
    }
    out.push_back({"get window", s.call(SYS_ioctl, s.b, TIOCGWINSZ, s.put(80, winsize{}))});
    out.push_back({"size", s.get<long>(80)});
    return out;
}
} // namespace

void terminals(const LinuxModel& model, unsigned count)
{
    bool host;
    {
        Side probe(nullptr);
        auto r = open_pair(probe);
        host = !r;
        if (!host)
        {
            std::printf("SKIP host PTY (%s), testing model only\n", std::strerror(-r));
        }
    }
    auto trace = [&](const char* title, Sequence seq)
    {
        if (host)
        {
            compare(model, title, std::move(seq), pair_setup, terminal);
        }
        else
        {
            Side s(&model);
            pair_setup(s);
            for (auto op : seq)
            {
                auto out = terminal(s, op);
                require(out.front().value == (op.name == "packet" ? 1 : 0), title);
                auto field = [&](std::string_view key)
                {
                    auto it = std::find_if(out.begin(), out.end(), [=](Field f) { return f.name == key; });
                    require(it != out.end(), title);
                    return it->value;
                };
                if (op.name == "limit")
                {
                    require(field("read") == std::min(op.arg + 1, 4096), title);
                }
                if (op.name == "canonical")
                {
                    require(field("read") == 4, title);
                }
                if (op.name == "raw")
                {
                    require(field("read") == (op.flags & IGNCR ? 3 : 4), title);
                }
                if (op.name == "hangup")
                {
                    require(field("read after close") == (op.arg ? 0 : -EIO), title);
                }
                else
                {
                    require(!field("tcgets") && !field("get window"), title);
                }
            }
        }
    };
    trace("canonical length", {{"limit", 4094}, {"limit", 4095}, {"limit", 4101}});
    trace("packet and hangup", {{"packet"}, {"hangup", 1}});
    Random rng{std::mt19937(0xa608)};
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence seq;
        for (int j = 0; j < 10; ++j)
        {
            switch (rng(5))
            {
                case 0:
                    seq.push_back({"canonical", int(rng(2)), rng.pick({0, ICRNL, IGNCR}), rng.pick({127, 8, 35})});
                    break;
                case 1:
                    seq.push_back(
                        {"raw",
                         rng.pick({0, 1, 3, 8}),
                         rng.pick({0, ICRNL, IGNCR, INLCR, ISTRIP, INLCR | ICRNL}),
                         int(rng(3))}
                    );
                    break;
                case 2:
                    seq.push_back(
                        {"output",
                         0,
                         0,
                         rng.pick({0, OPOST, OPOST | ONLCR, OPOST | OCRNL, OPOST | ONLCR | OCRNL, OPOST | ONOCR})}
                    );
                    break;
                case 3:
                    seq.push_back({"window", int(rng(100)), int(rng(200))});
                    break;
                default:
                    seq.push_back({"flush", int(rng(4))});
            }
        }
        seq.push_back({"hangup", int(i % 2)});
        trace("PTY", std::move(seq));
    }
    std::printf("PASS PTY %u %ssequences\n", count, host ? "" : "model-only ");
}
} // namespace differential
