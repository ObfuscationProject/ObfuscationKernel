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
    underrun, // Reserved. Device events have no submission epoch.
    lost,
    missed_refill, // Published exhaustion racing submission, without explicit XRUN.
};

struct Completion
{
    Token token;
    u32 frames;
    Outcome outcome;
};

// Stop results, stable until configure. RELEASE alone does not prove consumption.
constexpr u32 position_uncertain = 1; // Discarding stop, remaining periods unresolved.
constexpr u32 position_underrun = 2;  // Reserved and ignored.

struct Position
{
    u64 submitted;
    u64 completed; // Published whole periods in frames, modulo 2^64.
    u64 timestamp_ns;
    u32 available;
    u32 latency_frames; // ~0U if unknown.
    u32 flags{};
};

// Published under ModuleDeviceClass::audio. The driver owns all DMA storage.
// Calls are serialized outside IRQ context. Bound waits even if the clock stalls.
class PlaybackDevice
{
public:
    [[nodiscard]] virtual Format capabilities() const = 0;
    virtual Status configure(Format format) = 0;
    // Copy before returning. Would-block and broken-pipe accept nothing.
    // If running dry at publication, return broken-pipe or latch and post missed_refill.
    virtual Status submit(Token token, std::span<const std::byte> pcm) = 0;
    virtual Status start() = 0;
    // Poll the transport without blocking. Tag terminal events with the epoch and zero frames.
    // Report all current consumption as of the poll unless returning a terminal event.
    // Report loss even while idle. Infer exhaustion only from published consumption.
    virtual Result<u32> reap(std::span<Completion> completions) = 0;
    [[nodiscard]] virtual Position position() const = 0;
    // Success fences the old stream and leaves position().completed final until configure.
    // Flag unresolved periods. Ignore device underrun events across stream reuse.
    virtual Status stop(bool discard) = 0;
    // Keep DMA charged and listed for shutdown until reset is acknowledged.
    // Return busy for deferred IRQ retirement so shutdown can retry once.
    virtual Status reset() = 0;

protected:
    ~PlaybackDevice() = default;
};

// Distribution boot glue calls this once under the kernel lock before userland.
Status attach_module_playback(std::string_view device);
} // namespace ok::audio
