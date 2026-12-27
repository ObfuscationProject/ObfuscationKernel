#pragma once

#include "ok/audio/device.hpp"
#include "ok/core/fixed.hpp"

namespace ok::audio
{
enum class State : u32
{
    idle,
    acquired,
    configured,
    prepared,
    running,
    draining,
    xrun,
    lost,
    shutdown,
};

struct Owner
{
    const void* file{};
    u32 pid{};
    u64 generation{};

    constexpr bool operator==(const Owner&) const = default;
};

struct Progress
{
    u64 submitted{}, completed{}, discarded{};
    u64 underruns{}, missed_refills{};
    bool uncertain{};

    void consume()
    {
        completed += period_frames;
    }
};

// One serialized output. Only the node holds the gate, including for snapshots.
class Service final : NonCopyable
{
public:
    Status attach(PlaybackDevice& device, std::string_view name)
    {
        if (device_ || state_ != State::idle)
        {
            return Status::busy();
        }
        if (name.empty() || device.capabilities() != playback_format)
        {
            return Status::invalid_argument();
        }
        if (auto status = name_.assign(name); !status)
        {
            return status;
        }
        device_ = &device;
        return {};
    }

    [[nodiscard]] std::string_view name() const
    {
        return name_.view();
    }

    [[nodiscard]] State state() const
    {
        return state_;
    }

    [[nodiscard]] Owner owner() const
    {
        return owner_;
    }

    [[nodiscard]] u64 epoch() const
    {
        return epoch_;
    }

    [[nodiscard]] u64 changes() const
    {
        return changes_;
    }

    [[nodiscard]] u64 session() const
    {
        return session_;
    }

    [[nodiscard]] bool admitted() const
    {
        return admitted_;
    }

    [[nodiscard]] u32 queued() const
    {
        return queued_;
    }

    [[nodiscard]] Progress progress() const
    {
        return progress_;
    }

    [[nodiscard]] Position position() const
    {
        auto position = device_->position();
        if (!timing_valid_)
        {
            position.timestamp_ns = 0;
            position.latency_frames = ~0U;
        }
        return position;
    }

    [[nodiscard]] bool present() const
    {
        return device_ && state_ != State::lost && state_ != State::shutdown;
    }

    [[nodiscard]] bool writable() const
    {
        return !blocked_
               && ((state_ == State::prepared && queued_ < periods) || (state_ == State::running && queued_ <= refill));
    }

    // A new session can never adopt PCM from its predecessor.
    Status change_session(u64 generation, bool active)
    {
        if (!present())
        {
            return Status::no_device();
        }
        // Reserve the final generation for revocation.
        if (session_ == ~u64{} || (active && session_ == ~u64{} - 1))
        {
            return Status::overflow();
        }
        if (generation != session_ + 1)
        {
            return Status::invalid_argument();
        }
        session_ = generation;
        admitted_ = false;
        if (owner_.file)
        {
            if (auto status = release(owner_); !status)
            {
                return status;
            }
        }
        admitted_ = active;
        return {};
    }

    // Copy the offer out before committing it. A competing commit invalidates it.
    [[nodiscard]] Result<Owner> offer(const void* file, u32 pid, u64 session) const
    {
        if (!present())
        {
            return Status::no_device();
        }
        if (!file || !pid || !admitted_ || session != session_)
        {
            return Status::denied();
        }
        if (owner_.file)
        {
            return owner_.file == file && owner_.pid == pid ? Result<Owner>(owner_) : Status::busy();
        }
        if (generation_ == ~u64{})
        {
            return Status::overflow();
        }
        return Owner{file, pid, generation_ + 1};
    }

    Status acquire(Owner proposed, u64 session)
    {
        auto current = offer(proposed.file, proposed.pid, session);
        if (!current || current.value() != proposed)
        {
            return Status::denied();
        }
        if (!owner_.file)
        {
            owner_ = proposed;
            generation_ = proposed.generation;
            progress_ = {};
            timing_valid_ = false;
            transition(State::acquired);
        }
        return {};
    }

    [[nodiscard]] Status check(Owner owner) const
    {
        if (!present())
        {
            return Status::no_device();
        }
        return owner.file && owner == owner_ ? Status::success() : Status::denied();
    }

    Status configure(Owner owner, Format format)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        // Exact admission precedes any products or narrowing.
        if (format != playback_format || (state_ != State::acquired && state_ != State::configured))
        {
            return Status::invalid_argument();
        }
        transition(State::configured);
        return {};
    }

    Status prepare(Owner owner)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        if (state_ != State::configured && state_ != State::xrun)
        {
            return Status::invalid_argument();
        }
        if (!device_->configure(playback_format))
        {
            return lose();
        }
        if (progress_.uncertain)
        {
            progress_.submitted = progress_.completed = progress_.discarded = 0;
            progress_.uncertain = false;
        }
        serial_base_ = serial_;
        accounted_ = device_->position().completed;
        timing_valid_ = true;
        transition(State::prepared);
        return {};
    }

    Status write(Owner owner, u64 epoch, std::span<const std::byte> pcm)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        if (pcm.size() != period_bytes)
        {
            return Status::invalid_argument();
        }
        if (state_ == State::xrun)
        {
            return Status::broken_pipe();
        }
        if (epoch != epoch_ || (state_ != State::prepared && state_ != State::running))
        {
            return Status::invalid_argument();
        }
        if (state_ == State::running)
        {
            if (auto status = update_running(); !status)
            {
                return status;
            }
        }
        if (queued_ == periods || blocked_)
        {
            return Status::would_block();
        }
        for (auto& slot : slots_)
        {
            if (!slot.serial)
            {
                if (serial_ == ~u64{})
                {
                    return lose();
                }
                const Token token{epoch_, serial_ + 1};
                if (auto status = device_->submit(token, pcm); !status)
                {
                    if (state_ == State::running && status.code() == StatusCode::broken_pipe)
                    {
                        auto stopped = stop(State::xrun, true);
                        return stopped ? status : stopped;
                    }
                    if (status.code() != StatusCode::would_block)
                    {
                        return lose();
                    }
                    blocked_ = true;
                    return status;
                }
                ++serial_;
                slot = token;
                ++queued_;
                progress_.submitted += period_frames;
                return {};
            }
        }
        return lose();
    }

    Status start(Owner owner)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        if (state_ != State::prepared || queued_ < target)
        {
            return Status::invalid_argument();
        }
        if (!device_->start())
        {
            return lose();
        }
        transition(State::running);
        return {};
    }

    Status drain(Owner owner)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        if (state_ != State::running)
        {
            return Status::invalid_argument();
        }
        if (auto status = update_running(); !status)
        {
            return status;
        }
        transition(State::draining);
        return {};
    }

    Status drop(Owner owner)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        if (state_ == State::acquired)
        {
            return Status::invalid_argument();
        }
        return stop(State::configured, true);
    }

    Status release(Owner owner)
    {
        if (auto status = check(owner); !status)
        {
            return status;
        }
        owner_ = {};
        return stop(State::idle, true);
    }

    Status shutdown()
    {
        if (state_ == State::shutdown)
        {
            return {};
        }
        admitted_ = false;
        if (state_ == State::lost)
        {
            // Committed shutdown has parked peers and retired IRQ delivery.
            if (retry_reset_)
            {
                retry_reset_ = false;
                quiesced_ = device_->reset().ok();
            }
            return quiesced_ ? Status::success() : Status::io_error();
        }
        if (owner_.file && !release(owner_))
        {
            retry_reset_ = false;
            return Status::io_error();
        }
        if (device_ && !device_->reset())
        {
            transition(State::lost);
            return Status::io_error();
        }
        transition(State::shutdown);
        return {};
    }

    // One batch per pass. The kernel never waits for the next period.
    Status service()
    {
        if (!present())
        {
            return Status::no_device();
        }
        std::array<Completion, periods> batch{};
        const auto count = device_->reap(batch);
        if (!count || count.value() > batch.size())
        {
            return lose();
        }
        if (blocked_ && device_->position().available)
        {
            blocked_ = false;
        }
        // Reap transfers the whole batch. Resolve terminal events only after accounting it.
        bool lost{}, underrun{}, missed{};
        for (u32 i = 0; i < count.value(); ++i)
        {
            const auto& record = batch[i];
            if (record.token.epoch != epoch_)
            {
                continue;
            }
            if (record.outcome == Outcome::lost)
            {
                lost = true;
                continue;
            }
            if (!streaming())
            {
                continue;
            }
            if (record.outcome == Outcome::underrun || record.outcome == Outcome::missed_refill)
            {
                underrun |= record.outcome == Outcome::underrun;
                missed |= record.outcome == Outcome::missed_refill;
                lost |= record.frames != 0;
                continue;
            }
            if (record.outcome != Outcome::consumed || record.frames != period_frames || state_ == State::prepared
                || record.token.serial <= serial_base_ || record.token.serial > serial_)
            {
                lost = true;
                continue;
            }
            for (auto& slot : slots_)
            {
                if (slot.serial && slot == record.token)
                {
                    slot = {};
                    --queued_;
                    progress_.consume();
                    accounted_ += period_frames;
                    break;
                }
            }
        }
        if (lost)
        {
            return lose();
        }
        if (underrun || missed || (!queued_ && state_ == State::running))
        {
            return stop(State::xrun, true, underrun);
        }
        if (!queued_ && state_ == State::draining)
        {
            return stop(State::configured, false);
        }
        return {};
    }

private:
    // Resolve exhaustion while it still belongs to the running stream.
    Status update_running()
    {
        auto status = service();
        return state_ == State::xrun ? Status::broken_pipe() : status;
    }

    [[nodiscard]] bool streaming() const
    {
        return state_ == State::running || state_ == State::draining || state_ == State::prepared;
    }

    void transition(State next)
    {
        state_ = next;
        ++changes_;
        if (next != State::running && next != State::draining)
        {
            ++epoch_;
        }
    }

    void forget()
    {
        if (!progress_.uncertain)
        {
            progress_.discarded += queued_ * period_frames;
        }
        queued_ = 0;
        blocked_ = false;
        slots_ = {};
    }

    Status stop(State next, bool discard, bool underrun = false)
    {
        if (streaming())
        {
            if (!device_->stop(discard))
            {
                return lose();
            }
            const auto position = device_->position();
            const u64 final = position.completed - accounted_;
            const bool uncertain = position.flags & position_uncertain;
            if (final > queued_ * period_frames || (state_ == State::prepared && final)
                || static_cast<u32>(final) % period_frames
                || (position.flags & ~(position_uncertain | position_underrun))
                || (uncertain && (!discard || state_ == State::prepared || final == queued_ * period_frames)))
            {
                return lose();
            }
            // The event queue can catch up after the last TX snapshot.
            if (underrun || (position.flags & position_underrun))
            {
                ++progress_.underruns;
                if (!discard)
                {
                    next = State::xrun;
                }
            }
            else if (next == State::xrun)
            {
                ++progress_.missed_refills;
            }
            // A returned buffer alone does not distinguish played from discarded.
            progress_.uncertain = uncertain;
            progress_.completed += final;
            queued_ -= static_cast<u32>(final) / period_frames;
        }
        forget();
        transition(next);
        return {};
    }

    Status lose()
    {
        admitted_ = false;
        owner_ = {};
        if (queued_ && state_ != State::prepared)
        {
            progress_.uncertain = true;
        }
        forget();
        transition(State::lost);
        // The attachment stays pinned even if reset cannot establish quiescence.
        const auto result = device_->reset();
        quiesced_ = result.ok();
        retry_reset_ = result.code() == StatusCode::busy;
        return Status::io_error();
    }

    PlaybackDevice* device_{};
    FixedString<48> name_{};
    State state_{};
    Owner owner_{};
    Progress progress_{};
    u64 generation_{}, session_{}, epoch_{}, serial_{}, serial_base_{}, changes_{};
    u64 accounted_{};
    bool admitted_{}, blocked_{}, quiesced_{}, retry_reset_{}, timing_valid_{};
    std::array<Token, periods> slots_{};
    u32 queued_{};
};

Service& playback();
} // namespace ok::audio
