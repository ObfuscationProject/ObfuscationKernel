// Two real transport endpoints on a simulated, lossy link.
#include <ok/net/tcp_transport.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <random>
#include <vector>

using namespace ok;
using namespace ok::net::tcp;
using namespace ok::net::wire;

namespace
{
u32 seed, step;
u64 losses, copies, reordered, closed, routes, probes, repeats;

#define CHECK(test)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(test))                                                                                                   \
        {                                                                                                              \
            std::fprintf(stderr, "duplex seed=%u step=%u line=%d: %s\n", seed, step, __LINE__, #test);                 \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

struct Frame
{
    std::array<std::byte, 128> bytes{};
    usize length{};
    u32 due{}, destination{};

    Bytes view() const
    {
        return Bytes{bytes}.first(length);
    }
};

struct End
{
    Connection<1024, 128, 32> core;
    std::array<std::byte, 768> data{};
    usize consumed{};
    u32 start{}, high{}, cursor{};
    std::array<bool, 768> fast{};
    u32 recover{}; // End of the flight whose recovery is watched, 0 without one.
    u32 route_until{}, pause_until{};
};

void transfer()
{
    std::mt19937 random{seed};
    End ends[2];
    std::vector<Frame> wire;
    constexpr Endpoint client{{10, 0, 0, 1}, 1111}, server{{10, 0, 0, 2}, 2222};
    for (auto& end : ends)
    {
        end.start = random();
        for (auto& byte : end.data)
        {
            byte = static_cast<std::byte>(random());
        }
    }
    CHECK(ends[0].core.active_open(client, server, ends[0].start - 1, 0));
    CHECK(ends[1].core.passive_open(server, ends[1].start - 1, 0));
    for (u32 i : {0, 1, 0})
    {
        Frame f;
        auto& c = ends[i].core;
        auto plan = c.prepare(f.bytes, 0);
        CHECK(plan && plan.value());
        f.length = plan.value()->length;
        CHECK(c.complete_transmit(plan.value()->token, true, 0));
        CHECK(ends[i ^ 1].core.receive(f.view(), 0));
    }
    for (auto& end : ends)
    {
        const auto written = end.core.write(end.data);
        CHECK(written && written.value() == end.data.size());
        end.pause_until = 15 + random() % 25;
    }

    u64 now{};
    u32 empty_run{};
    for (step = 1; step < 1500; ++step)
    {
        const bool faults = step < 120;
        now += faults ? 100 : 200;
        for (usize j = 0; j < wire.size();)
        {
            if (wire[j].due > step)
            {
                ++j;
                continue;
            }
            reordered += j != 0;
            auto& end = ends[wire[j].destination];
            CHECK(end.core.receive(wire[j].view(), now));
            auto state = end.core.snapshot();
            // One ACK can end a recovery and begin that of the next flight.
            const u32 acknowledged = state.send_unacknowledged - end.start;
            if (!state.recovering || acknowledged >= end.recover)
            {
                end.fast.fill(false);
                end.recover = state.recovering ? end.high : 0;
            }
            if (!state.peer_window)
            {
                // Persist retires the old flight. Credit can resume at UNA.
                ++closed;
                end.cursor = state.send_unacknowledged - end.start;
            }
            wire.erase(wire.begin() + j);
        }
        bool done = wire.empty();
        for (u32 i : {0, 1})
        {
            auto& end = ends[i];
            auto& c = end.core;
            auto& source = ends[i ^ 1].data;
            if (faults && random() % 40 == 0)
            {
                end.pause_until = step + random() % 24;
            }
            if (faults && random() % 54 == 0)
            {
                end.route_until = step + 1 + random() % 6;
            }
            auto buffered = c.snapshot().receive_buffered;
            if (buffered && (!faults || step >= end.pause_until))
            {
                std::array<std::byte, 128> read{};
                const usize size = faults ? 1 + random() % read.size() : read.size();
                auto n = c.read(std::span{read}.first(size));
                CHECK(n && n.value() && end.consumed + n.value() <= source.size());
                CHECK(std::equal(read.begin(), read.begin() + n.value(), source.begin() + end.consumed));
                end.consumed += n.value();
                empty_run = 0;
            }
            // No byte may be submitted twice in a burst without feedback.
            std::array<bool, 768> submitted{};
            for (usize turn = 0;; ++turn)
            {
                CHECK(turn <= submitted.size() + 1);
                const auto before = c.snapshot();
                if (!before.recovering)
                {
                    end.fast.fill(false);
                    end.recover = 0;
                }
                const auto wake = c.next_deadline();
                Frame f;
                auto p = c.prepare(f.bytes, now);
                CHECK(p);
                if (!p.value())
                {
                    CHECK(c.next_deadline() > now);
                    break;
                }
                CHECK(wake <= now);
                done = false;
                f.length = p.value()->length;
                const bool failed = faults && step < end.route_until;
                const bool blocked = faults && random() % 25 == 0;
                const bool accepted = !failed && !blocked;
                CHECK(c.complete_transmit(p.value()->token, accepted, now, failed));
                if (!accepted)
                {
                    routes += failed;
                    const auto after = c.snapshot();
                    CHECK(after.send_next == before.send_next && after.retransmissions == before.retransmissions);
                    if (failed)
                    {
                        const auto retry = c.prepare(f.bytes, now);
                        CHECK(retry && !retry.value());
                    }
                    break;
                }
                auto ip = ipv4(f.view());
                CHECK(ip);
                auto segment = tcp(ip.value());
                CHECK(segment);
                const auto& s = segment.value();
                if (s.payload.empty())
                {
                    CHECK(++empty_run < 64);
                }
                else
                {
                    empty_run = 0;
                    const u32 at = s.fields.sequence - end.start, last = at + s.payload.size();
                    const u32 head = before.send_unacknowledged - end.start;
                    CHECK(at >= head && last <= end.data.size());
                    CHECK(std::equal(s.payload.begin(), s.payload.end(), end.data.begin() + at));
                    for (u32 byte = at; byte < last; ++byte)
                    {
                        CHECK(!submitted[byte]);
                        submitted[byte] = true;
                    }
                    const bool due = before.retransmit_deadline && before.retransmit_deadline <= now;
                    if (!before.peer_window)
                    {
                        CHECK(due && at == head && last == head + 1);
                        ++probes;
                    }
                    else
                    {
                        CHECK(last - head <= before.peer_window);
                        // Only loss recovery can go back within a live flight.
                        if (at < end.cursor)
                        {
                            CHECK(due ? at == head : before.recovering);
                            if (!due)
                            {
                                CHECK(!end.fast[at]);
                                end.fast[at] = true;
                            }
                        }
                        if (due || last > end.cursor)
                        {
                            end.cursor = last;
                        }
                    }
                    repeats += at < end.high;
                    end.high = std::max(end.high, last);
                }
                if (faults && random() % 10 == 0)
                {
                    ++losses;
                    continue;
                }
                f.destination = i ^ 1;
                f.due = step + 1 + (faults ? random() % 5 : 0);
                wire.push_back(f);
                if (faults && random() % 8 == 0)
                {
                    ++copies;
                    f.due += random() % 4;
                    wire.push_back(f);
                }
            }
            const auto state = c.snapshot();
            CHECK(state.state == State::established && state.failure == Failure::none);
            done &= end.consumed == source.size() && !state.send_buffered && !state.flight;
        }
        if (done && !faults)
        {
            return;
        }
    }
    CHECK(false);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 1)
    {
        // Rescue followed by a higher SACK, two distinct recoveries, two that touch.
        for (u32 replay : {8554, 14542, 8432})
        {
            seed = replay;
            transfer();
        }
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    seed = argc > 1 ? std::strtoul(argv[1], nullptr, 0) : 1;
    u32 runs{};
    do
    {
        transfer();
        ++runs;
        ++seed;
    } while (argc == 1 && std::chrono::steady_clock::now() < until);
    if (argc == 1)
    {
        CHECK(losses && copies && reordered && closed && routes && probes && repeats);
    }
    std::printf(
        "PASS TCP duplex scope=model runs=%u losses=%llu duplicates=%llu reordered=%llu closed=%llu routes=%llu "
        "probes=%llu repeats=%llu\n",
        runs,
        (unsigned long long)losses,
        (unsigned long long)copies,
        (unsigned long long)reordered,
        (unsigned long long)closed,
        (unsigned long long)routes,
        (unsigned long long)probes,
        (unsigned long long)repeats
    );
}
