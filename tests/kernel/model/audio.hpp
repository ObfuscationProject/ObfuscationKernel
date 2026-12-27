#pragma once

#include "ok/audio/service.hpp"

namespace ok::audio::model
{
// One bounded device ring. Completion injection is independent of submission.
class Fake final : public PlaybackDevice
{
public:
    Format capabilities() const override
    {
        return format;
    }

    Status configure(Format request) override
    {
        if (configured || request != format || fail_configure)
        {
            return Status::io_error();
        }
        flags = 0;
        configured = true;
        return {};
    }

    Status submit(Token token, std::span<const std::byte> pcm) override
    {
        if (!configured || pcm.size() != period_bytes || fail_submit)
        {
            return Status::io_error();
        }
        if (consume_on_submit && !consume())
        {
            return Status::io_error();
        }
        if (running && !depth)
        {
            return Status::broken_pipe();
        }
        if (blocked || depth == periods)
        {
            return Status::would_block();
        }
        const auto slot = (head + depth) % periods;
        tokens[slot] = token;
        for (usize i = 0; i < pcm.size(); ++i)
        {
            storage[slot][i] = pcm[i];
        }
        ++depth;
        submitted += period_frames;
        return {};
    }

    Status start() override
    {
        if (!configured || running || !depth || fail_start)
        {
            return Status::io_error();
        }
        running = true;
        return {};
    }

    bool post(Completion record)
    {
        if (pending == events.size())
        {
            return false;
        }
        events[pending++] = record;
        return true;
    }

    bool take()
    {
        if (!running || held == depth)
        {
            return false;
        }
        ++held;
        return true;
    }

    bool publish()
    {
        if (!held || !post({tokens[head], period_frames, Outcome::consumed}))
        {
            return false;
        }
        --held;
        completed += period_frames;
        head = (head + 1) % periods;
        --depth;
        return true;
    }

    bool consume()
    {
        return take() && publish();
    }

    Result<u32> reap(std::span<Completion> out) override
    {
        if (lost || pending > out.size())
        {
            return Status::io_error();
        }
        for (u32 i = 0; i < pending; ++i)
        {
            out[i] = events[i];
        }
        return oversize ? periods + 1 : std::exchange(pending, 0U);
    }

    Position position() const override
    {
        return {submitted, completed, timestamp, blocked ? 0 : periods - depth, latency, flags};
    }

    Status stop(bool discard) override
    {
        ++stops;
        if (fail_stop || !configured || (!discard && depth))
        {
            return Status::io_error();
        }
        if (consume_on_stop && !consume())
        {
            return Status::io_error();
        }
        if (running && depth && uncertain_on_stop)
        {
            flags |= position_uncertain;
        }
        if (xrun_on_stop)
        {
            flags |= position_underrun;
        }
        last_discard = discard;
        clear();
        return {};
    }

    Status reset() override
    {
        ++resets;
        if (busy_reset)
        {
            return Status::busy();
        }
        if (fail_reset)
        {
            return Status::io_error();
        }
        clear();
        return {};
    }

    void clear()
    {
        depth = pending = held = 0;
        running = configured = false;
        for (auto& period : storage)
        {
            period.fill(std::byte{});
        }
    }

    Format format{playback_format};
    bool configured{}, running{}, blocked{}, lost{}, last_discard{}, oversize{};
    bool xrun_on_stop{}, consume_on_stop{}, consume_on_submit{}, uncertain_on_stop{};
    bool fail_configure{}, fail_start{}, fail_submit{}, fail_stop{}, fail_reset{}, busy_reset{};
    u32 head{}, depth{}, held{}, pending{}, stops{}, resets{}, flags{};
    u32 latency{~0U};
    u64 timestamp{}, submitted{}, completed{};
    std::array<Token, periods> tokens{};
    std::array<Completion, periods> events{};
    std::array<std::array<std::byte, period_bytes>, periods> storage{};
};

inline Status check_playback()
{
    static constinit Fake device{};
    static constexpr std::array<std::byte, period_bytes> pcm{};
    Service service;
    const Owner owner{&device, 1, 1};
    if (!service.attach(device, "fake") || !service.change_session(1, true) || !service.acquire(owner, 1)
        || !service.configure(owner, playback_format) || !service.prepare(owner))
    {
        return Status::fault("playback model setup");
    }
    for (u32 i = 0; i < target; ++i)
    {
        if (!service.write(owner, service.epoch(), pcm))
        {
            return Status::fault("playback model prefill");
        }
    }
    if (!service.start(owner) || !device.take() || !service.service() || service.progress().completed
        || service.writable())
    {
        return Status::fault("playback model unpublished completion");
    }
    device.uncertain_on_stop = device.xrun_on_stop = true;
    if (!device.publish() || !device.consume() || !service.service() || !service.writable() || !device.take()
        || !service.change_session(2, false) || device.depth || !device.last_discard)
    {
        return Status::fault("playback model completion and revoke");
    }
    const auto progress = service.progress();
    if (!progress.uncertain || progress.completed != 2 * period_frames || progress.discarded || progress.underruns != 1)
    {
        return Status::fault("playback model stop position and XRUN");
    }
    return service.shutdown();
}
} // namespace ok::audio::model
