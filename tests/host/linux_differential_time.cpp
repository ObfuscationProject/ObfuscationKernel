#include "linux_differential_common.hpp"

#include <sys/time.h>

namespace differential
{
namespace
{
void empty(Side&)
{
}

Observation clock_step(Side& s, Step op)
{
    Observation out;
    auto clock = op.arg;
    if (op.name == "clock")
    {
        for (auto call : {SYS_clock_gettime, SYS_clock_getres})
        {
            auto r = s.call(call, clock, s.put(0, timespec{-1, -1}));
            out.push_back({call == SYS_clock_getres ? "getres" : "gettime", r});
            if (!r)
            {
                auto [seconds, ns] = s.get<timespec>(0);
                out.push_back(
                    {"normalized timespec",
                     seconds >= 0 && ns >= 0 && ns < 1000000000 && (call != SYS_clock_getres || seconds || ns)}
                );
            }
        }
        out.push_back({"null resolution", s.call(SYS_clock_getres, clock, 0)});
    }
    else
    {
        timespec request{op.options == -2 ? -1 : 0, op.options == -2 ? 0 : op.options};
        auto input = s.put(0, request);
        if (op.options == -3)
        {
            input = 1;
        }
        auto rem = s.put(64, timespec{123, 456});
        auto r = op.name == "nanosleep" ? s.call(SYS_nanosleep, input, rem)
                                        : s.call(SYS_clock_nanosleep, clock, op.flags, input, rem);
        out.push_back({op.name, r});
        auto t = s.get<timespec>(64);
        out.push_back({"remainder sec", t.tv_sec});
        out.push_back({"remainder ns", t.tv_nsec});
    }
    return out;
}

void timer_setup(Side& s)
{
    s.a = s.call(SYS_timerfd_create, CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    sigevent event{};
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGALRM;
    auto r = s.call(SYS_timer_create, CLOCK_MONOTONIC, s.put(0, event), s.base + 80);
    require(s.a >= 0 && r == 0, "timer setup");
    s.arena = s.get<int>(80);
    s.cleanup = [](Side& side)
    {
        require(!side.call(SYS_timer_delete, side.arena), "timer cleanup");
        for (int which : {ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF})
        {
            require(!side.call(SYS_setitimer, which, side.put(0, itimerval{}), 0), "disarm interval timer");
        }
    };
}

void setting(Side& s, Observation& out, size_t at, bool us)
{
    // itimerspec and itimerval have the same four-long x86_64 layout.
    auto [interval, fraction, sec, sub] = s.get<std::array<long, 4>>(at);
    out.push_back({"interval", interval});
    out.push_back({"fraction", fraction});
    out.push_back({"armed", sec != 0 || sub != 0});
    out.push_back({"valid remainder", sec >= 0 && sub >= 0 && sub < (us ? 1000000 : 1000000000)});
}

Observation timer_step(Side& s, Step op)
{
    Observation out;
    auto [name, n, flags, kind] = op;
    if (name == "createfd")
    {
        int fd = s.call(SYS_timerfd_create, n, flags);
        out.push_back({name, fd < 0 ? fd : 0});
        if (fd >= 0)
        {
            out.push_back({"cloexec", s.call(SYS_fcntl, fd, F_GETFD)});
            out.push_back({"nonblock", s.call(SYS_fcntl, fd, F_GETFL) & O_NONBLOCK});
            s.close(fd);
        }
    }
    else if (name == "create")
    {
        sigevent ev{};
        ev.sigev_notify = flags;
        ev.sigev_signo = kind;
        auto r = s.call(SYS_timer_create, n, flags < 0 ? 0 : s.put(0, ev), s.base + 80);
        out.push_back({name, r});
        if (!r)
        {
            auto id = s.get<int>(80);
            out.push_back({"delete", s.call(SYS_timer_delete, id)});
            out.push_back({"stale", s.call(SYS_timer_getoverrun, id)});
        }
    }
    else if (name == "alarm")
    {
        auto previous = s.call(SYS_alarm, n);
        out.push_back({name, previous > 0 ? 1 : previous});
    }
    else
    {
        const bool us = name == "itimer";
        // Use zero or distant deadlines only. No elapsed-time comparison.
        auto request = s.put(
            0,
            std::array<long, 4>{
                kind,
                kind ? 123 : 0,
                n < 0 ? 0 : n,
                n == -2 ? 1000000000
                : n < 0 ? -1
                        : 0
            }
        );
        if (n == -3)
        {
            request = 1;
        }
        auto old = s.base + 128;
        auto r = us                  ? s.call(SYS_setitimer, flags, request, old)
                 : name == "timerfd" ? s.call(SYS_timerfd_settime, s.a, flags, request, old)
                                     : s.call(SYS_timer_settime, s.arena, flags, request, old);
        out.push_back({name, r});
        if (!r)
        {
            setting(s, out, 128, us);
        }
    }
    for (int which : {ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF})
    {
        auto r = s.call(SYS_getitimer, which, s.base + 128);
        out.push_back({"getitimer", r});
        if (!r)
        {
            setting(s, out, 128, true);
        }
    }
    for (bool fd : {false, true})
    {
        auto r = fd ? s.call(SYS_timerfd_gettime, s.a, s.base + 128) : s.call(SYS_timer_gettime, s.arena, s.base + 128);
        out.push_back({fd ? "timerfd_gettime" : "timer_gettime", r});
        if (!r)
        {
            setting(s, out, 128, false);
        }
    }
    out.push_back({"overrun", s.call(SYS_timer_getoverrun, s.arena)});
    s.poll(out, s.a, POLLIN);
    return out;
}

void stamp_setup(Side& s)
{
    s.file = s.call(SYS_openat, AT_FDCWD, s.path("stamp"), O_CREAT | O_EXCL | O_RDWR, 0600);
    s.a = s.call(SYS_openat, AT_FDCWD, s.path("stamp"), O_PATH);
    require(s.a >= 0, "timestamp O_PATH");
    require(
        s.file >= 0 && !s.call(SYS_symlinkat, s.path("stamp"), AT_FDCWD, s.path("stamp-link", 64)),
        "timestamp file"
    );
    s.cleanup = [](Side& side)
    {
        for (auto name : {"stamp-link", "stamp"})
        {
            side.call(SYS_unlinkat, AT_FDCWD, side.path(name), 0);
        }
    };
}

Observation stamp(Side& s, Step op)
{
    const char* paths[] = {"stamp", "stamp-link", "", "absent"};
    int which = op.options & 7;
    int flags = op.options >> 3;
    int fd = which == 2 || which == 4 ? s.file : which == 7 ? s.a : AT_FDCWD;
    Word path = which == 5 || op.name == "empty" ? s.path("") : which >= 4 ? 0 : s.path(paths[which]);
    std::array<timespec, 2> times{{{12345, op.arg}, {54321, op.flags}}};
    auto r = s.call(SYS_utimensat, fd, path, op.name == "now" ? 0 : s.put(64, times), flags);
    Observation out{{op.name, r}};
    for (auto name : {"stamp", "stamp-link", "."})
    {
        if (*name == '.' && which != 5)
        {
            continue;
        }
        auto stat = s.call(SYS_newfstatat, AT_FDCWD, s.path(name), s.base + 256, AT_SYMLINK_NOFOLLOW);
        out.push_back({name, stat});
        if (stat)
        {
            continue;
        }
        auto info = s.get<struct stat>(256);
        for (bool access : {true, false})
        {
            // Following the symlink can itself update atime under relatime.
            // Compare it only when this call explicitly sets the link's time.
            if (access && S_ISLNK(info.st_mode)
                && (r || which != 1 || !(flags & AT_SYMLINK_NOFOLLOW) || op.arg == int(UTIME_OMIT)))
            {
                continue;
            }
            auto t = access ? info.st_atim : info.st_mtim;
            // Explicit values round-trip, NOW takes the side's own clock.
            bool explicit_time = t.tv_sec == 12345 || t.tv_sec == 54321;
            out.push_back({"timestamp initialized", t.tv_sec != 0});
            out.push_back({"seconds", explicit_time ? t.tv_sec : 0});
            out.push_back({"nanoseconds", explicit_time ? t.tv_nsec : 0});
        }
    }
    return out;
}

bool quiet_timer(Side& s)
{
    sigevent ev{};
    ev.sigev_notify = SIGEV_NONE;
    auto r = s.call(SYS_timer_create, CLOCK_MONOTONIC, s.put(0, ev), s.base + 80);
    if (!s.model && (r == -EPERM || r == -EACCES || r == -ENOSYS))
    {
        std::printf("SKIP host timer sequences (%s), testing model only\n", std::strerror(-r));
        return false;
    }
    require(!r, "quiet timer creation");
    auto id = s.get<int>(80);
    for (int sec : {3600, 0})
    {
        itimerspec request{{}, {sec, 0}};
        require(
            !s.call(SYS_timer_settime, id, 0, s.put(0, request), 0) && !s.call(SYS_timer_gettime, id, s.base + 128),
            "quiet timer disarm"
        );
        auto value = s.get<itimerspec>(128).it_value;
        // Some hosts return a stale remainder after disarming SIGEV_NONE.
        // Check the model's contract independently in that case.
        if (s.model || sec)
        {
            require(bool(value.tv_sec || value.tv_nsec) == bool(sec), "quiet timer readback");
        }
    }
    require(!s.call(SYS_timer_delete, id), "quiet timer deletion");
    return true;
}

void other_user(const LinuxModel& model)
{
    Side s(&model);
    stamp_setup(s);
    for (int mode : {0600, 0666})
    {
        require(s.call(SYS_fchmod, s.file, mode) == 0, "permission setup");
        model.owner(false);
        for (int a : {int(UTIME_NOW), int(UTIME_OMIT), 123})
        {
            for (int b : {int(UTIME_NOW), int(UTIME_OMIT), 456})
            {
                auto result = stamp(s, {"times", a, b, 4}).front().value;
                int expected = a == int(UTIME_OMIT) && b == int(UTIME_OMIT) ? 0
                               : a == int(UTIME_NOW) && b == int(UTIME_NOW) ? (mode == 0666 ? 0 : -EACCES)
                                                                            : -EPERM;
                require(result == expected, "non-owner utimensat");
            }
        }
        model.owner(true);
    }
}

} // namespace

void clocks(const LinuxModel& model, unsigned count)
{
    Random rng{std::mt19937(0xa60a)};
    Sequence all;
    for (int id = -8; id <= 12; ++id)
    {
        if (id >= 0 || (id & 3) != 3)
        {
            all.push_back({"clock", id});
        }
    }
    compare(model, "clock IDs including alarm clocks", all, empty, clock_step);
    compare(
        model,
        "wake alarm sleep permission",
        {{"clock_sleep", 8}, {"clock_sleep", 9, TIMER_ABSTIME}, {"clock_sleep", 8, 4}, {"clock_sleep", 9, 0, -3}},
        empty,
        clock_step
    );
    Side host(nullptr), kernel(&model);
    compare(
        model,
        "past process CPU sleep",
        {{"clock_sleep", CLOCK_PROCESS_CPUTIME_ID, TIMER_ABSTIME}},
        empty,
        clock_step
    );
    for (Side* s : {&host, &kernel})
    {
        auto self = clock_step(*s, {"clock_sleep", CLOCK_THREAD_CPUTIME_ID}).front().value;
        require(self == -EINVAL || (!s->model && self == -EOPNOTSUPP), "self CPU sleep policy");
    }
    bool have_timers = quiet_timer(host);
    quiet_timer(kernel);
    auto timers_case = [&](const char* title, Sequence seq)
    {
        if (have_timers)
        {
            compare(model, title, std::move(seq), timer_setup, timer_step);
            return;
        }
        Side s(&model);
        timer_setup(s);
        for (auto op : seq)
        {
            auto out = timer_step(s, op);
            for (auto [field, value] : out)
            {
                if (field == "valid remainder")
                {
                    require(value, title);
                }
                if (field == "timerfd_gettime" || field == "timer_gettime" || field == "getitimer"
                    || field == "overrun")
                {
                    require(!value, title);
                }
            }
            if (op.name == "itimer" && !op.arg)
            {
                require(!out.front().value || op.options < 0 || op.flags > 2, title);
            }
        }
    };
    timers_case(
        "timer capabilities",
        {{"create", 4, SIGEV_NONE}, {"create", 5, SIGEV_NONE}, {"create", 6, SIGEV_NONE}}
    );
    timers_case("disarmed timerfd interval", {{"timerfd", 0, 1, 7}, {"timerfd", 3600, 0, 0}});
    timers_case("timerfd bad input before flags", {{"timerfd", -3, 4}});
    timers_case("disarmed CPU interval", {{"itimer", 0, ITIMER_VIRTUAL, 5}, {"itimer", 0, ITIMER_PROF, 3}});
    compare(model, "cwd empty timestamp path", {{"times", 456, 123, 5 | (AT_EMPTY_PATH << 3)}}, stamp_setup, stamp);
    compare(model, "cwd null timestamp path", {{"times", 456, 123, 6}}, stamp_setup, stamp);
    compare(
        model,
        "path-only futimens",
        {{"times", 456, 123, 7}, {"empty", 456, 123, 7 | (AT_EMPTY_PATH << 3)}},
        stamp_setup,
        stamp
    );
    compare(model, "omit both bypasses lookup", {{"times", int(UTIME_OMIT), int(UTIME_OMIT), 2}}, stamp_setup, stamp);
    compare(model, "timestamp name before malformed nanoseconds", {{"times", 456, -1, 3}}, stamp_setup, stamp);
    compare(
        model,
        "explicit now and omit",
        {{"times", 456, 123}, {"times", int(UTIME_NOW), int(UTIME_OMIT)}, {"now"}},
        stamp_setup,
        stamp
    );
    compare(
        model,
        "descriptor timestamp flags",
        {{"times", 123, int(UTIME_OMIT), 4 | (AT_SYMLINK_NOFOLLOW << 3)}},
        stamp_setup,
        stamp
    );
    for (unsigned i = 0; i < count; ++i)
    {
        Sequence clocks, timers, stamps;
        for (int j = 0; j < 10; ++j)
        {
            int ns = rng.pick({0, 0, -1, -2, -3, 1000000000});
            int clock = rng.pick({0, 1, 4, 5, 6, 7, 8, 9, 10, 11, 99});
            int flags = rng.pick({0, TIMER_ABSTIME, 4});
            if (clock == 0)
            {
                flags = 0; // Absolute realtime sleep is outside the adapter.
            }
            clocks.push_back(
                rng(3) == 0 ? Step{"clock", int(rng(14))}
                : rng(2)    ? Step{"nanosleep", 0, 0, ns}
                            : Step{"clock_sleep", clock, flags, ns}
            );
            int value = rng.pick({0, 0, 3600, -1, -2, -3}), interval = rng.pick({0, 7, -1});
            switch (rng(6))
            {
                case 0:
                    timers.push_back({"createfd", int(rng(13)), rng.pick({0, int(TFD_CLOEXEC), int(TFD_NONBLOCK), 8})});
                    break;
                case 1:
                    timers.push_back(
                        {"create",
                         rng.pick({0, 1, 2, 3, 4, 5, 6, 10, 12}),
                         rng.pick({-1, SIGEV_NONE + 0, SIGEV_SIGNAL + 0, 17}),
                         rng.pick({0, SIGALRM, 65})}
                    );
                    break;
                case 2:
                    timers.push_back({"alarm", rng.pick({0, 3600})});
                    break;
                case 3:
                    timers.push_back({"itimer", value, int(rng(4)), interval});
                    break;
                default:
                    timers.push_back(
                        {rng.pick({"timerfd", "posix"}), flags == 1 && value > 0 ? 2000000000 : value, flags, interval}
                    );
            }
            int path = rng(5);
            int at = rng.pick({0, AT_SYMLINK_NOFOLLOW, AT_EMPTY_PATH, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, 8});
            stamps.push_back(
                {rng(6) ? "times" : "now",
                 rng.pick({int(UTIME_NOW), int(UTIME_OMIT), 456, -1}),
                 rng.pick({int(UTIME_NOW), int(UTIME_OMIT), 123, 1000000000}),
                 path | (at << 3)}
            );
        }
        compare(model, "clock and sleep", clocks, empty, clock_step);
        timers_case("timers", std::move(timers));
        compare(model, "timestamps", stamps, stamp_setup, stamp);
    }
    std::puts("SKIP host second UID (single-user fixture), testing 18 non-owner utimensat cases on model only");
    other_user(model);
    std::printf("PASS time %u sequences (%u model-only)\n", count * 3, have_timers ? 0 : count);
}
} // namespace differential
