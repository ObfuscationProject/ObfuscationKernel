#pragma once

// Private record of why an ext4 mount first latched its sticky failure.
//
// Once Ext4FileSystem sets failed_, every later write, create and fsync on the
// mount returns EIO with a generic message; the device status that caused it
// is gone. The writer's translation units call note() at each latch site, on
// the transition only, and the first call since boot keeps its site and the
// Status message. The kernel's interrupt report (src/user/runtime) prints it
// once as OK_EXT4_LATCH; fs code never emits report lines itself.
//
// Kernel-internal: this header lives under src/ so the exported SDK headers
// (and with them the module ABI) do not change.

#include "ok/core/types.hpp"

#include <atomic>
#include <string_view>

namespace ok::fs::ext4_detail
{

// Latch sites, named after the function that sets failed_.
namespace latch_site
{
inline constexpr std::string_view io_status = "io_status";
inline constexpr std::string_view drain_detached = "drain_detached";
inline constexpr std::string_view clean_marker = "restore_dirty_marker";
inline constexpr std::string_view node = "node";
inline constexpr std::string_view namespace_mutation = "namespace_mutation";
inline constexpr std::string_view undo_overflow = "undo_abort";
inline constexpr std::string_view journal_commit = "journal_commit";
} // namespace latch_site

class LatchRecord
{
public:
    static constexpr usize reason_capacity = 96;

    struct Cause
    {
        std::string_view site{};
        std::string_view reason{};

        [[nodiscard]] explicit operator bool() const
        {
            return !site.empty();
        }
    };

    // Keeps the first cause and ignores later ones. The reason is copied (a
    // Status message may view a caller's buffer) and kept on one line.
    void note(std::string_view site, std::string_view reason)
    {
        // An exchange, not a compare-exchange: i386 has no CMPXCHG and a
        // freestanding kernel links no libatomic.
        if (claimed_.exchange(true, std::memory_order_acquire))
        {
            return;
        }
        site_ = site;
        usize length = reason.size() < reason_capacity ? reason.size() : reason_capacity;
        for (usize i = 0; i < length; ++i)
        {
            const char value = reason[i];
            reason_[i] = value == '"' ? '\'' : (value < ' ' || value == 0x7f) ? ' ' : value;
        }
        length_ = length;
        published_.store(true, std::memory_order_release);
    }

    [[nodiscard]] Cause first() const
    {
        if (!published_.load(std::memory_order_acquire))
        {
            return {};
        }
        return {site_, {reason_, length_}};
    }

    // True exactly once, after the first cause is published: the report
    // prints the cause on its first pass that sees it and never again.
    [[nodiscard]] bool claim_report()
    {
        return published_.load(std::memory_order_acquire) && !reported_.exchange(true, std::memory_order_acq_rel);
    }

private:
    std::atomic<bool> claimed_{false}, published_{false}, reported_{false};
    std::string_view site_{};
    char reason_[reason_capacity]{};
    usize length_{0};
};

// The kernel-wide record every Ext4FileSystem notes into.
inline constinit LatchRecord latch_record{};

} // namespace ok::fs::ext4_detail
