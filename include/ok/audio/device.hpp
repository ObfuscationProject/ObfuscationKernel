#pragma once

#include "ok/core/types.hpp"

#include <span>

namespace ok::audio
{
constexpr std::string_view playback_interface{"ok.audio.playback.v1"};
constexpr u32 s16le = 1;
constexpr u32 period_frames = 960, periods = 6, target = 5, refill = 3;
constexpr u32 period_bytes = period_frames * 4;

struct Format
{
    u32 encoding;
    u32 rate;
    u32 channels;
    u32 frames;
    u32 depth;

    constexpr bool operator==(const Format&) const = default;
};

constexpr Format playback_format{s16le, 48000, 2, period_frames, periods};

struct Token
{
    u64 epoch;
    u64 serial;

    constexpr bool operator==(const Token&) const = default;
};

enum class Outcome : u32
{
    consumed,
    underrun,
    lost,
};

struct Completion
{
    Token token;
    u32 frames;
    Outcome outcome;
};

struct Position
{
    u64 submitted;
    u64 completed; // Consumed frames in whole periods, modulo 2^64.
    u64 timestamp_ns;
    u32 available;
    u32 latency_frames; // ~0U if unknown.
};

// Published under ModuleDeviceClass::audio. The driver owns all DMA storage.
// Calls are serialized outside IRQ context. Control waits must have a deadline.
class PlaybackDevice
{
public:
    [[nodiscard]] virtual Format capabilities() const = 0;
    virtual Status configure(Format format) = 0;
    // Copy before returning. Would-block and broken-pipe accept nothing.
    // If running dry at publication, return broken-pipe or latch and post an underrun.
    virtual Status submit(Token token, std::span<const std::byte> pcm) = 0;
    virtual Status start() = 0;
    // Poll the transport without blocking. Tag terminal events with the epoch and zero frames.
    // Report all current consumption as of the poll unless returning a terminal event.
    // Report pending loss before XRUN and both before any overflow of the batch.
    virtual Result<u32> reap(std::span<Completion> completions) = 0;
    [[nodiscard]] virtual Position position() const = 0;
    // Success fences the old stream and leaves position().completed final until configure.
    // Count only consumed periods, including any racing stop. Retain storage on failure.
    virtual Status stop(bool discard) = 0;
    virtual Status reset() = 0;

protected:
    ~PlaybackDevice() = default;
};

// Distribution boot glue calls this once under the kernel lock before userland.
Status attach_module_playback(std::string_view device);
} // namespace ok::audio
