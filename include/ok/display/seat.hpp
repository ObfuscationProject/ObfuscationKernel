#pragma once

// The display and input mechanism of seat0 (docs/modules/display-input.md):
// the attached scanout and input devices, the seat lease, dumb buffer
// records, present, software vblank and the bounded per-device input queues.
//
// This class is pure state: it owns no memory and knows no process. The
// native runtime (src/user/runtime/display.cpp) supplies the buffer storage
// (sealed shared-memory files from the native page pool, which draws from the
// kernel frame allocator), the caller's pid, the clock and the user copies;
// the kernel glue (src/driver/display_seat.cpp) attaches module devices.
// Every call runs under the kernel lock.

#include "ok/core/fixed.hpp"
#include "ok/display/device.hpp"
#include "ok/sched/task_table.hpp"
#include "ok/uapi/display.h"
#include "ok/uapi/input.h"

#include <array>
#include <atomic>
#include <span>
#include <string_view>
#include <type_traits>

namespace ok::display
{

inline constexpr usize max_scanouts = OK_DISPLAY_MAX_DEVICES;
static_assert(max_scanouts <= 32);
inline constexpr usize max_inputs = OK_INPUT_MAX_DEVICES;
inline constexpr usize max_buffers = OK_DISPLAY_MAX_BUFFERS;
// One service pass (drain) pulls at most input_drain_rounds batches of
// input_drain_batch records from a device. A device's queue holds two full
// passes, so a burst of 100 key events (200 records: each key and its SYN
// report) survives a client that reads only after the pass that took it all;
// past that bound the oldest record is dropped and counted (`dropped`). The
// queues cost 8 KiB per input slot, 64 KiB for seat0's eight slots.
inline constexpr usize input_drain_batch = 16;
inline constexpr usize input_drain_rounds = 16;
inline constexpr usize input_queue_capacity = 512;
static_assert((input_queue_capacity & (input_queue_capacity - 1)) == 0, "the input queue is a power of two");
static_assert(
    input_queue_capacity >= 2 * input_drain_batch * input_drain_rounds,
    "a device queue holds two full service passes"
);
inline constexpr usize display_event_capacity = 16;
inline constexpr usize buffer_page_size = 4096;
// A dumb buffer covers at most 1920x1080 XRGB8888 (2025 pages).
inline constexpr usize max_buffer_bytes = 1920u * 1080u * 4u;
// mmap offset of buffer handle H on a display descriptor: H windows of 16 MiB,
// so every offset fits a 32-bit profile's off_t.
inline constexpr u64 buffer_offset_stride = u64{1} << 24;
inline constexpr u32 default_refresh_mhz = 60000;
// The rescue chord that revokes the lease from whoever holds it: Ctrl+Alt+
// Backspace on any seat input device (evdev codes, either Ctrl and Alt key).
inline constexpr u16 chord_left_ctrl = 29, chord_right_ctrl = 97, chord_left_alt = 56, chord_right_alt = 100,
                     chord_key = 14;

using SeatPid = u64;

// Takes the seat's input instead of the lease holder's reads of /dev/input: the
// window service (docs/modules/window-service.md). Called under the kernel lock.
class InputTaker
{
public:
    // Queried at delivery, since CONNECT need not wait for a seat pass.
    virtual bool takes() = 0;
    // Each bit names a scanout still awaiting its retirement blank.
    virtual void seat_lost(u32 pending, bool blanked) = 0;
    virtual void retirement_blanked(u32 displays) = 0;

    virtual bool retirement_pending() const
    {
        return false;
    }

    virtual void input_lost(u32 device, u64 now_ns) = 0;
    // The absolute x and y ranges are empty for a device without them.
    // False leaves this batch in the raw queue.
    virtual bool input(u32 device, std::span<const ok_input_event> events, const std::array<InputAxis, 2>& axes) = 0;
    // Collect wakes once for all accepted records, including losses.
    virtual void finish_input() = 0;
    // Confirm a decision only once all the screens are black.
    virtual u64 blanks(u64 now_ns) = 0;
    virtual void blanked(u64 generation, bool performed) = 0;
    // False substitutes black. Report only a successful full-screen update.
    virtual Result<bool> begin_present(u32 display, u32 serial) = 0;
    virtual void presented(u32 display, u32 serial) = 0;

protected:
    ~InputTaker() = default;
};

// What the runtime keeps per buffer to reach its pages; opaque here.
struct BufferStorage
{
    std::array<u64, 3> words{};
    constexpr bool operator==(const BufferStorage&) const = default;
};

struct BufferRecord
{
    bool used{false};
    bool reserved{false};
    u32 handle{0};
    u32 display{0};
    SeatPid owner{0};
    u32 width{0};
    u32 height{0};
    u32 pitch{0};
    u32 format{0};
    usize length{0};
    BufferStorage storage{};
};

struct PresentResult
{
    u64 sequence{0};
    u64 deadline_ns{0};
};

class Seat final
{
public:
    constexpr Seat() = default;
    Seat(const Seat&) = delete;
    Seat& operator=(const Seat&) = delete;

    // --- Devices -----------------------------------------------------------
    Result<u32> add_scanout(ScanoutDevice& device, std::string_view name)
    {
        for (u32 index = 0; index < max_scanouts; ++index)
        {
            if (!scanouts_[index].device)
            {
                const auto mode = device.mode();
                if (!mode.width || !mode.height || mode.pitch < mode.width * 4u || !device.framebuffer())
                {
                    return Status::invalid_argument("scanout device reports no usable mode");
                }
                auto& slot = scanouts_[index];
                if (auto status = slot.name.assign(name); !status)
                {
                    return status;
                }
                slot.device = &device;
                slot.mode = mode;
                if (!slot.mode.refresh_mhz)
                {
                    slot.mode.refresh_mhz = default_refresh_mhz;
                }
                slot.pending_count = 0;
                slot.event_head = slot.event_count = 0;
                slot.presents = 0;
                return index;
            }
        }
        return Status::no_space("every display slot is attached");
    }

    Result<u32> add_input(InputDevice& device, std::string_view name)
    {
        for (u32 index = 0; index < max_inputs; ++index)
        {
            if (!inputs_[index].device)
            {
                auto& slot = inputs_[index];
                if (auto status = slot.name.assign(name); !status)
                {
                    return status;
                }
                slot.device = &device;
                slot.head = slot.count = 0;
                slot.dropped = 0;
                slot.delivered = 0;
                return index;
            }
        }
        return Status::no_space("every input slot is attached");
    }

    [[nodiscard]] bool has_scanout(u32 index) const
    {
        return index < max_scanouts && scanouts_[index].device;
    }

    [[nodiscard]] bool has_input(u32 index) const
    {
        return index < max_inputs && inputs_[index].device;
    }

    [[nodiscard]] const InputDevice* input_device(u32 index) const
    {
        return has_input(index) ? inputs_[index].device : nullptr;
    }

    [[nodiscard]] usize scanout_count() const
    {
        usize count = 0;
        for (const auto& slot : scanouts_)
        {
            count += slot.device ? 1 : 0;
        }
        return count;
    }

    [[nodiscard]] usize input_count() const
    {
        usize count = 0;
        for (const auto& slot : inputs_)
        {
            count += slot.device ? 1 : 0;
        }
        return count;
    }

    [[nodiscard]] std::string_view scanout_name(u32 index) const
    {
        return has_scanout(index) ? scanouts_[index].name.view() : std::string_view{};
    }

    [[nodiscard]] std::string_view input_name(u32 index) const
    {
        return has_input(index) ? inputs_[index].name.view() : std::string_view{};
    }

    // --- Lease -------------------------------------------------------------
    // `alive` says whether a recorded holder still exists; a dead holder's
    // lease is reclaimed (its retire may not have run yet).
    template <typename Alive>
    Result<u64> acquire(SeatPid pid, Alive&& alive)
    {
        if (!pid)
        {
            return Status::invalid_argument("seat lease needs a process");
        }
        if (holder_ == pid)
        {
            return generation_;
        }
        if (holder_ && alive(holder_))
        {
            return Status::busy("seat0 is leased to another process");
        }
        if (holder_)
        {
            static_cast<void>(end_lease());
        }
        holder_ = pid;
        recent_holder_.store(static_cast<uptr>(pid), std::memory_order_relaxed);
        ++generation_;
        // Input that arrived while nobody held the lease belongs to nobody.
        for (u32 i = 0; i < max_inputs; ++i)
        {
            auto& slot = inputs_[i];
            if (slot.device)
            {
                slot.head = slot.count = 0;
                slot.modifiers = 0;
                slot.loss_pending = false;
                slot.discarding = true;
                if (!slot.deactivating)
                {
                    static_cast<void>(slot.device->activate());
                    static_cast<void>(drain(i, 0, 64));
                }
            }
        }
        for (auto& slot : scanouts_)
        {
            slot.pending_count = 0;
            slot.event_head = slot.event_count = 0;
        }
        return generation_;
    }

    // Ends the holder's lease and starts retiring its active scanouts.
    // A blank or deactivate failure is reported after releasing the lease.
    // Without the lease the answer tells whether an ended one's picture is gone.
    Status release(SeatPid pid)
    {
        if (!pid || holder_ != pid)
        {
            for (const auto& slot : scanouts_)
            {
                if (slot.state == ScanoutState::blank)
                {
                    return Status::would_block("an earlier picture is still displayed");
                }
            }
            return Status::denied("caller does not hold the seat lease");
        }
        const auto [scanout, input] = end_lease();
        return scanout ? input : scanout;
    }

    [[nodiscard]] bool holds(SeatPid pid) const
    {
        return pid && holder_ == pid;
    }

    [[nodiscard]] SeatPid holder() const
    {
        return holder_;
    }

    [[nodiscard]] u64 generation() const
    {
        return generation_;
    }

    // True after a lease ended with scanouts deactivated, until consumed: the
    // kernel glue then lets its rescue console reclaim the displays.
    [[nodiscard]] bool take_reclaim()
    {
        if (!reclaim_)
        {
            return false;
        }
        // The platform reclaim hook is global. Never switch out a successor.
        for (const auto& slot : scanouts_)
        {
            if (slot.state != ScanoutState::idle)
            {
                return false;
            }
        }
        reclaim_ = false;
        return true;
    }

    // The kernel takes the lease back (the rescue chord). The former holder
    // reads one OK_DISPLAY_EVENT_LEASE_REVOKED per display it had, then EACCES
    // like any process without the lease. Returns the revoked pid, 0 if none.
    SeatPid revoke(u64 now_ns)
    {
        const auto pid = holder_;
        if (!pid)
        {
            return 0;
        }
        static_cast<void>(end_lease());
        revocation_ = pid;
        // At most one record per process, returned on retirement or last read.
        const auto index = revocation_for(pid);
        const auto count = scanout_count();
        if (index < revocations_.size() && count)
        {
            if (index == revocation_count_)
            {
                ++revocation_count_;
            }
            revocations_[index] = {pid, now_ns};
            // Attachment numbers are contiguous and slots are never detached.
            revoked_displays_[index] = static_cast<DisplayMask>((u64{1} << count) - 1);
        }
        return pid;
    }

    [[nodiscard]] bool revocation_pending(SeatPid pid, u32 display) const
    {
        const auto index = revocation_for(pid);
        return index < revocation_count_ && display < max_scanouts && (revoked_displays_[index] & (1U << display));
    }

    // The pid a revocation took the lease from since the last call, or 0.
    [[nodiscard]] SeatPid take_revocation()
    {
        const auto pid = revocation_;
        revocation_ = 0;
        return pid;
    }

    // The kernel's periodic pass (every native runtime step): while a lease is
    // held, every input device is drained into its queue, so the queues fill
    // from interrupts and ticks rather than only when the holder reads, and the
    // rescue chord is seen even when the holder never reads. Returns the pid
    // the chord revoked the lease from, or 0.
    SeatPid service(u64 now_ns)
    {
        u32 blanked = 0;
        for (u32 i = 0; i < max_scanouts; ++i)
        {
            if (scanouts_[i].retiring())
            {
                static_cast<void>(retire_scanout(i, blanked));
            }
        }
        if (taker_ && blanked)
        {
            taker_->retirement_blanked(blanked);
        }
        if (const u64 generation = taker_ ? taker_->blanks(now_ns) : 0)
        {
            bool success = true;
            bool performed = false;
            for (auto& slot : scanouts_)
            {
                if (slot.state != ScanoutState::active)
                {
                    continue;
                }
                if (slot.blank_generation != generation)
                {
                    if (!blank(slot))
                    {
                        success = false;
                        continue;
                    }
                    slot.blank_generation = generation;
                }
                performed = true;
            }
            if (success)
            {
                taker_->blanked(generation, performed);
            }
        }
        for (u32 index = 0; index < max_inputs; ++index)
        {
            auto& slot = inputs_[index];
            if (slot.deactivating && slot.device->deactivate())
            {
                slot.deactivating = false;
                if (holder_)
                {
                    static_cast<void>(slot.device->activate());
                }
            }
            if (holder_ && slot.device && drain(index, now_ns))
            {
                return revoke(now_ns);
            }
        }
        if (holder_)
        {
            hand_over();
        }
        return 0;
    }

    [[nodiscard]] bool retirement_pending() const
    {
        for (const auto& slot : scanouts_)
        {
            if (slot.retiring())
            {
                return true;
            }
        }
        for (const auto& slot : inputs_)
        {
            if (slot.deactivating)
            {
                return true;
            }
        }
        // A compositor view can still be mapped after every device stopped.
        return taker_ && taker_->retirement_pending();
    }

    void set_input_taker(InputTaker& taker)
    {
        taker_ = &taker;
    }

    // The holder for a caller without the kernel lock: may be a moment old.
    [[nodiscard]] SeatPid recent_holder() const
    {
        return recent_holder_.load(std::memory_order_relaxed);
    }

    // Readiness for poll and for blocked reads; a caller without the lease is
    // "ready" because its read returns at once (EACCES or LEASE_REVOKED).
    [[nodiscard]] bool display_readable(SeatPid pid, u32 display, u64 now_ns) const
    {
        if (!has_scanout(display))
        {
            return true;
        }
        if (!holds(pid) || revocation_pending(pid, display))
        {
            return true;
        }
        const auto& slot = scanouts_[display];
        if (slot.event_count)
        {
            return true;
        }
        for (usize index = 0; index < slot.pending_count; ++index)
        {
            if (slot.pending[index].deadline_ns <= now_ns)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool input_readable(SeatPid pid, u32 index) const
    {
        if (!has_input(index) || !holds(pid))
        {
            return true;
        }
        return inputs_[index].count && !(taker_ && taker_->takes());
    }

    [[nodiscard]] bool input_from_interrupt(u32 index) const
    {
        if (!has_input(index))
        {
            return false;
        }
        const auto& slot = inputs_[index];
        return slot.count && slot.origins[slot.head] == InputOrigin::interrupt;
    }

    // The earliest instant a blocked display read becomes ready, or 0.
    [[nodiscard]] u64 next_display_deadline(u32 display) const
    {
        if (!has_scanout(display))
        {
            return 0;
        }
        u64 earliest = 0;
        const auto& slot = scanouts_[display];
        for (usize index = 0; index < slot.pending_count; ++index)
        {
            const auto deadline = slot.pending[index].deadline_ns;
            if (!earliest || deadline < earliest)
            {
                earliest = deadline;
            }
        }
        return earliest;
    }

    // Process exit: the lease ends and every buffer the process owned is
    // destroyed; `release_storage(const BufferStorage &)` frees each one.
    // Device errors belong to the seat. Only storage errors stop cleanup.
    template <typename Release>
    Status retire(
        SeatPid pid,
        Release&& release_storage,
        Status* scanout_error = nullptr,
        Status* input_error = nullptr
    )
    {
        Status result{};
        if (const auto index = revocation_for(pid); index < revocation_count_)
        {
            forget_revocation(index);
        }
        if (pid && holder_ == pid)
        {
            const auto [scanout, input] = end_lease();
            if (scanout_error)
            {
                *scanout_error = scanout;
            }
            if (input_error)
            {
                *input_error = input;
            }
        }
        for (auto& buffer : buffers_)
        {
            if (buffer.used && buffer.owner == pid)
            {
                if (auto status = release_storage(buffer.storage); !status && result)
                {
                    result = status;
                }
                buffer = {};
            }
        }
        return result;
    }

    // --- Buffers -----------------------------------------------------------
    // Validates a request and reserves a record; the caller allocates
    // `length` bytes of storage and commits, or cancels.
    Result<BufferRecord*> reserve_buffer(SeatPid pid, u32 display, u32 width, u32 height, u32 format, u32 flags)
    {
        if (!has_scanout(display))
        {
            return Status::no_device("display has no attached device");
        }
        if (flags)
        {
            return Status::invalid_argument("buffer flags are reserved");
        }
        if (format != OK_DISPLAY_FORMAT_XRGB8888)
        {
            return Status::invalid_argument("buffer format is not XRGB8888");
        }
        const auto& mode = scanouts_[display].mode;
        if (!width || !height || width > mode.width || height > mode.height)
        {
            return Status::invalid_argument("buffer exceeds the display mode");
        }
        const u64 pitch = u64{width} * 4u;
        const u64 bytes = pitch * height;
        if (bytes > max_buffer_bytes)
        {
            return Status::invalid_argument("buffer exceeds the dumb buffer bound");
        }
        for (u32 index = 0; index < max_buffers; ++index)
        {
            if (!buffers_[index].used && !buffers_[index].reserved)
            {
                auto& buffer = buffers_[index];
                buffer = {};
                buffer.handle = index + 1;
                buffer.display = display;
                buffer.owner = pid;
                buffer.width = width;
                buffer.height = height;
                buffer.pitch = static_cast<u32>(pitch);
                buffer.format = format;
                buffer.length =
                    static_cast<usize>((bytes + buffer_page_size - 1) / buffer_page_size * buffer_page_size);
                buffer.reserved = true; // commit_buffer or cancel_buffer ends it.
                return &buffer;
            }
        }
        return Status::system_file_limit("every dumb buffer slot is in use");
    }

    Status commit_buffer(BufferRecord& buffer, const BufferStorage& storage)
    {
        if (!buffer.reserved || !buffer.handle || buffer.handle > max_buffers
            || &buffers_[buffer.handle - 1] != &buffer)
        {
            return Status::invalid_argument("buffer reservation is not this seat's");
        }
        buffer.storage = storage;
        buffer.reserved = false;
        buffer.used = true;
        return {};
    }

    void cancel_buffer(BufferRecord& buffer)
    {
        if (buffer.reserved && buffer.handle && buffer.handle <= max_buffers && &buffers_[buffer.handle - 1] == &buffer)
        {
            buffer = {};
        }
    }

    [[nodiscard]] static constexpr u64 offset_of(u32 handle)
    {
        return u64{handle} * buffer_offset_stride;
    }

    // Only the owner, on the display it was created for.
    Result<const BufferRecord*> owned_buffer(SeatPid pid, u32 display, u32 handle) const
    {
        if (!handle || handle > max_buffers || !buffers_[handle - 1].used)
        {
            return Status::invalid_argument("no such buffer handle");
        }
        const auto& buffer = buffers_[handle - 1];
        if (buffer.owner != pid || buffer.display != display)
        {
            return Status::denied("buffer belongs to another process or display");
        }
        return &buffer;
    }

    Result<const BufferRecord*> mapped_buffer(SeatPid pid, u32 display, u64 offset, usize length) const
    {
        if (offset % buffer_offset_stride)
        {
            return Status::invalid_argument("offset names no buffer");
        }
        const auto handle = offset / buffer_offset_stride;
        if (handle > max_buffers)
        {
            return Status::invalid_argument("offset names no buffer");
        }
        auto buffer = owned_buffer(pid, display, static_cast<u32>(handle));
        if (!buffer)
        {
            return buffer.status();
        }
        if (!length || length > buffer.value()->length)
        {
            return Status::invalid_argument("mapping exceeds the buffer");
        }
        return buffer;
    }

    template <typename Release>
    Status destroy_buffer(SeatPid pid, u32 display, u32 handle, Release&& release_storage)
    {
        auto buffer = owned_buffer(pid, display, handle);
        if (!buffer)
        {
            return buffer.status();
        }
        auto& record = buffers_[handle - 1];
        const auto status = release_storage(record.storage);
        record = {};
        return status;
    }

    [[nodiscard]] usize buffers_on(u32 display) const
    {
        usize count = 0;
        for (const auto& buffer : buffers_)
        {
            count += buffer.used && buffer.display == display ? 1 : 0;
        }
        return count;
    }

    [[nodiscard]] usize buffer_count() const
    {
        usize count = 0;
        for (const auto& buffer : buffers_)
        {
            count += buffer.used ? 1 : 0;
        }
        return count;
    }

    // --- Vblank ------------------------------------------------------------
    // Whole nanoseconds in one period. Boundaries keep the fraction too.
    [[nodiscard]] u64 period_ns(u32 display) const
    {
        return vblank_scale / refresh_mhz(display);
    }

    [[nodiscard]] u64 sequence_at(u32 display, u64 now_ns) const
    {
        const u64 rate = refresh_mhz(display);
        const u64 tail = now_ns % vblank_scale;
        // Split the remaining 10^12 ns at a millisecond so even a u32 rate fits.
        constexpr u64 ms = 1'000'000;
        const u64 fraction = (tail / ms * rate + tail % ms * rate / ms) / ms;
        return now_ns / vblank_scale * rate + fraction;
    }

    [[nodiscard]] Result<u64> deadline_of(u32 display, u64 sequence) const
    {
        const u64 rate = refresh_mhz(display);
        const u64 whole = sequence / rate;
        const u64 tail = sequence % rate;
        // Round up once, at the boundary. Both remainders are below the u32 rate.
        const u64 fraction = tail * (vblank_scale / rate) + (tail * (vblank_scale % rate) + rate - 1) / rate;
        if (whole > (~u64{0} - fraction) / vblank_scale)
        {
            return Status::overflow("vblank deadline exceeds the monotonic clock");
        }
        return whole * vblank_scale + fraction;
    }

    // --- Present -----------------------------------------------------------
    // Copies the buffer into the device's scanout, flushes it and returns the
    // vblank sequence the flip is latched on (the next one). `page(storage,
    // index)` returns the kernel address of one 4 KiB page of the buffer.
    template <typename Page>
    Result<PresentResult> present(
        SeatPid pid,
        u32 display,
        u32 handle,
        u32 flags,
        u64 now_ns,
        Page&& page,
        u32 scene = 0
    )
    {
        if (!has_scanout(display))
        {
            return Status::no_device("display has no attached device");
        }
        if (!holds(pid))
        {
            return Status::denied("present requires the seat lease");
        }
        if (flags & ~(OK_DISPLAY_PRESENT_WAIT_VBLANK | OK_DISPLAY_PRESENT_EVENT))
        {
            return Status::invalid_argument("unknown present flag");
        }
        auto owned = owned_buffer(pid, display, handle);
        if (!owned)
        {
            return owned.status();
        }
        const u64 sequence = sequence_at(display, now_ns) + 1;
        const auto deadline = deadline_of(display, sequence);
        if (!deadline)
        {
            return deadline.status();
        }
        const auto& buffer = *owned.value();
        auto& slot = scanouts_[display];
        if (slot.retiring())
        {
            return Status::would_block("display still retiring");
        }
        if ((flags & OK_DISPLAY_PRESENT_EVENT) && slot.pending_count == slot.pending.size())
        {
            return Status::would_block("too many unread flip events");
        }
        if (slot.state == ScanoutState::idle)
        {
            // A late reclaim could replace the new scanout.
            if (auto status = settle_rescue_console(false); !status)

            {
                return status;
            }
            // Push black into retained host resources before attaching them.
            if (auto status = blank(slot); !status)
            {
                return status;
            }
            if (auto status = slot.device->activate(); !status)
            {
                return status;
            }
            slot.state = ScanoutState::active;
            slot.blank_generation = 0;
        }
        auto* target = reinterpret_cast<std::byte*>(slot.device->framebuffer());
        if (!target)
        {
            return Status::fault("scanout device lost its framebuffer");
        }
        const u32 rows = buffer.height < slot.mode.height ? buffer.height : slot.mode.height;
        const u32 row_bytes = (buffer.width < slot.mode.width ? buffer.width : slot.mode.width) * 4u;
        const auto allowed = taker_ ? taker_->begin_present(display, scene) : Result<bool>{true};
        if (!allowed)
        {
            return allowed.status();
        }
        const bool outdated = !allowed.value();
        for (u32 row = 0; row < rows && !outdated; ++row)
        {
            usize source = usize{row} * buffer.pitch;
            usize copied = 0;
            while (copied < row_bytes)
            {
                const auto* base = page(buffer.storage, source / buffer_page_size);
                if (!base)
                {
                    return Status::fault("dumb buffer lost a page");
                }
                const usize within = source % buffer_page_size;
                usize chunk = buffer_page_size - within;
                if (chunk > row_bytes - copied)
                {
                    chunk = row_bytes - copied;
                }
                auto* destination = target + usize{row} * slot.mode.pitch + copied;
                for (usize index = 0; index < chunk; ++index)
                {
                    destination[index] = base[within + index];
                }
                copied += chunk;
                source += chunk;
            }
        }
        const auto flushed = outdated ? blank(slot) : slot.device->flush(0, 0, row_bytes / 4u, rows);
        if (!flushed)
        {
            return flushed;
        }
        if (taker_ && !outdated && rows == slot.mode.height && row_bytes == slot.mode.width * 4u)
        {
            taker_->presented(display, scene);
        }
        ++slot.presents;
        if (flags & OK_DISPLAY_PRESENT_EVENT)
        {
            slot.pending[slot.pending_count++] = {sequence, deadline.value(), handle};
        }
        return PresentResult{sequence, deadline.value()};
    }

    [[nodiscard]] u64 presents(u32 display) const
    {
        return has_scanout(display) ? scanouts_[display].presents : 0;
    }

    [[nodiscard]] bool active(u32 display) const
    {
        return has_scanout(display) && scanouts_[display].state != ScanoutState::idle;
    }

    // --- Display events ----------------------------------------------------
    Result<usize> read_display_events(SeatPid pid, u32 display, u64 now_ns, std::span<ok_display_event> out)
    {
        if (!has_scanout(display))
        {
            return Status::no_device("display has no attached device");
        }
        if (const auto index = revocation_for(pid);
            index < revocation_count_ && (revoked_displays_[index] & (1U << display)) && !out.empty())
        {
            out[0] = {sizeof(ok_display_event), OK_DISPLAY_EVENT_LEASE_REVOKED, 0, revocations_[index].at, 0, 0};
            revoked_displays_[index] &= ~(1U << display);
            if (!revoked_displays_[index])
            {
                forget_revocation(index);
            }
            return usize{1};
        }
        if (!holds(pid))
        {
            return Status::denied("display events require the seat lease");
        }
        auto& slot = scanouts_[display];
        // Flips whose vblank has started become events, oldest first.
        usize kept = 0;
        for (usize index = 0; index < slot.pending_count; ++index)
        {
            const auto flip = slot.pending[index];
            const auto deadline = flip.deadline_ns;
            if (deadline <= now_ns && slot.event_count < slot.events.size())
            {
                push_event(
                    slot,
                    {sizeof(ok_display_event), OK_DISPLAY_EVENT_VBLANK, flip.sequence, deadline, flip.handle, 0}
                );
            }
            else
            {
                slot.pending[kept++] = flip;
            }
        }
        slot.pending_count = kept;
        if (!slot.event_count)
        {
            return Status::would_block("no display event is due");
        }
        usize count = 0;
        while (count < out.size() && slot.event_count)
        {
            out[count++] = slot.events[slot.event_head];
            slot.event_head = (slot.event_head + 1) % slot.events.size();
            --slot.event_count;
        }
        return count;
    }

    // --- Input -------------------------------------------------------------
    // Drains the device into its bounded queue (dropping the oldest when it
    // overflows and counting them) and returns the queued events.
    Result<usize> read_input(SeatPid pid, u32 index, u64 now_ns, std::span<ok_input_event> out)
    {
        if (!has_input(index))
        {
            return Status::no_device("input slot has no attached device");
        }
        if (!holds(pid))
        {
            return Status::denied("input events require the seat lease");
        }
        auto& slot = inputs_[index];
        if (drain(index, now_ns))
        {
            static_cast<void>(revoke(now_ns));
            return Status::denied("the rescue chord revoked the seat lease");
        }
        hand_over();
        if (!slot.count)
        {
            return Status::would_block("no input event is queued");
        }
        usize count = 0;
        while (count < out.size() && slot.count)
        {
            out[count++] = slot.queue[slot.head];
            slot.head = (slot.head + 1) % slot.queue.size();
            --slot.count;
            ++slot.delivered;
        }
        return count;
    }

    Result<ok_input_device_info> input_info(u32 index) const
    {
        if (!has_input(index))
        {
            return Status::no_device("input slot has no attached device");
        }
        const auto& slot = inputs_[index];
        ok_input_device_info info{};
        info.size = sizeof(info);
        info.version = OK_INPUT_UAPI_VERSION;
        info.capabilities = slot.device->capabilities();
        info.queue_capacity = static_cast<u32>(slot.queue.size());
        info.dropped = slot.dropped;
        info.queued = static_cast<u32>(slot.count);
        copy_name(slot.name.view(), info.name, sizeof(info.name));
        return info;
    }

    Result<ok_input_axis_info> input_axis(u32 index, u32 code) const
    {
        if (!has_input(index))
        {
            return Status::no_device("input slot has no attached device");
        }
        const auto& device = *inputs_[index].device;
        if (code > 0xffff || !(device.capabilities() & (1u << OK_INPUT_TYPE_ABS)))
        {
            return Status::not_found("the input device has no such absolute axis");
        }
        auto range = device.axis(static_cast<u16>(code));
        if (!range)
        {
            return range.status();
        }
        // A driver's empty range would make every reader divide by zero.
        if (range.value().minimum >= range.value().maximum)
        {
            return Status::not_found("the input device reports an empty axis range");
        }
        ok_input_axis_info info{};
        info.size = sizeof(info);
        info.axis = code;
        info.minimum = range.value().minimum;
        info.maximum = range.value().maximum;
        info.resolution = range.value().resolution;
        return info;
    }

    Result<ok_display_info> display_info(u32 display) const
    {
        if (!has_scanout(display))
        {
            return Status::no_device("display has no attached device");
        }
        const auto& slot = scanouts_[display];
        ok_display_info info{};
        info.size = sizeof(info);
        info.version = OK_DISPLAY_UAPI_VERSION;
        const auto count = slot.device->mode_count();
        info.mode_count = static_cast<u32>(count < OK_DISPLAY_MAX_MODES ? count : OK_DISPLAY_MAX_MODES);
        info.active_mode = static_cast<u32>(slot.device->active_mode());
        info.max_buffers = static_cast<u32>(max_buffers);
        info.buffers = static_cast<u32>(buffers_on(display));
        copy_name(slot.name.view(), info.name, sizeof(info.name));
        for (u32 index = 0; index < info.mode_count; ++index)
        {
            const auto source = slot.device->mode_at(index);
            auto& mode = info.modes[index];
            mode.size = sizeof(mode);
            mode.width = source.width;
            mode.height = source.height;
            mode.refresh_mhz = source.refresh_mhz ? source.refresh_mhz : default_refresh_mhz;
            mode.format = OK_DISPLAY_FORMAT_XRGB8888;
            mode.flags = source.hardware_vblank ? 0u : OK_DISPLAY_MODE_SOFTWARE_VBLANK;
        }
        return info;
    }

    // The lease holder switches the display to one of its modes. Buffers keep
    // their size (present clips to the mode); the holder reads
    // OK_DISPLAY_EVENT_MODE_CHANGED with the new mode index and no VBLANK of
    // an earlier present.
    Status set_mode(SeatPid pid, u32 display, u64 mode, u64 now_ns)
    {
        if (!has_scanout(display))
        {
            return Status::no_device("display has no attached device");
        }
        auto& slot = scanouts_[display];
        if (mode >= slot.device->mode_count() || mode >= OK_DISPLAY_MAX_MODES)
        {
            return Status::invalid_argument("no such display mode");
        }
        if (!holds(pid))
        {
            return Status::denied("mode setting requires the seat lease");
        }
        if (slot.retiring())
        {
            return Status::would_block("display still retiring");
        }
        if (mode == slot.device->active_mode())
        {
            return Status::success();
        }
        if (auto status = slot.device->set_mode(static_cast<usize>(mode)); !status)
        {
            return status;
        }
        slot.blank_generation = 0; // A mode change may replace the framebuffer.
        const auto changed = slot.device->mode();
        if (!changed.width || !changed.height || changed.pitch < changed.width * 4u || !slot.device->framebuffer())
        {
            return Status::fault("display reported no usable mode after the switch");
        }
        slot.mode = changed;
        if (!slot.mode.refresh_mhz)
        {
            slot.mode.refresh_mhz = default_refresh_mhz;
        }
        // It ends every flip before it, told or not, so the queue has room for it.
        slot.pending_count = 0;
        slot.event_head = slot.event_count = 0;
        push_event(
            slot,
            {sizeof(ok_display_event),
             OK_DISPLAY_EVENT_MODE_CHANGED,
             sequence_at(display, now_ns),
             now_ns,
             static_cast<u32>(mode),
             0}
        );
        return Status::success();
    }

    [[nodiscard]] u32 input_dropped(u32 index) const
    {
        return has_input(index) ? inputs_[index].dropped : 0;
    }

private:
    static constexpr u64 vblank_scale = 1'000'000'000'000;

    [[nodiscard]] u32 refresh_mhz(u32 display) const
    {
        return has_scanout(display) ? scanouts_[display].mode.refresh_mhz : default_refresh_mhz;
    }

    struct Flip
    {
        u64 sequence{0};
        u64 deadline_ns{0};
        u32 handle{0};
    };

    struct Revocation
    {
        SeatPid pid{};
        u64 at{};
    };

    // Separate masks avoid alignment padding in every process slot.
    using DisplayMask = std::conditional_t<(max_scanouts <= 8), u8, u32>;

    [[nodiscard]] usize revocation_for(SeatPid pid) const
    {
        for (usize index = 0; index < revocation_count_; ++index)
        {
            if (revocations_[index].pid == pid)
            {
                return index;
            }
        }
        return revocation_count_;
    }

    // Keep poll proportional to the number of readers still owed an event.
    void forget_revocation(usize index)
    {
        --revocation_count_;
        revocations_[index] = revocations_[revocation_count_];
        revoked_displays_[index] = revoked_displays_[revocation_count_];
    }

    enum class ScanoutState : u8
    {
        idle,
        active,
        blank,
        deactivate,
    };

    struct ScanoutSlot
    {
        ScanoutDevice* device{nullptr};
        FixedString<OK_DISPLAY_NAME_CAPACITY> name{};
        ScanoutMode mode{};
        ScanoutState state{};
        u64 blank_generation{};
        u64 presents{0};
        std::array<Flip, display_event_capacity> pending{};
        usize pending_count{0};
        std::array<ok_display_event, display_event_capacity> events{};
        usize event_head{0};
        usize event_count{0};

        bool retiring() const
        {
            return state == ScanoutState::blank || state == ScanoutState::deactivate;
        }
    };

    struct InputSlot
    {
        InputDevice* device{nullptr};
        FixedString<OK_INPUT_DEVICE_NAME_CAPACITY> name{};
        std::array<ok_input_event, input_queue_capacity> queue{};
        std::array<InputOrigin, input_queue_capacity> origins{};
        usize head{0};
        usize count{0};
        u32 dropped{0};
        u64 delivered{0};
        u64 lost_at{};
        bool loss_pending{};
        bool discarding{};
        bool deactivating{};
        u8 modifiers{0}; // Rescue chord state: 1 Ctrl, 2 Alt.
    };

    static void copy_name(std::string_view name, char* out, usize capacity)
    {
        usize index = 0;
        for (; index + 1 < capacity && index < name.size(); ++index)
        {
            out[index] = name[index];
        }
        out[index] = '\0';
    }

    static void push_event(ScanoutSlot& slot, const ok_display_event& event)
    {
        slot.events[(slot.event_head + slot.event_count) % slot.events.size()] = event;
        ++slot.event_count;
    }

    static Status blank(ScanoutSlot& slot)
    {
        auto* pixels = slot.device->framebuffer();
        if (!pixels)
        {
            return Status::fault("scanout device lost its framebuffer");
        }
        for (usize at = 0; at < usize{slot.mode.pitch} / 4 * slot.mode.height; ++at)
        {
            pixels[at] = 0;
        }
        return slot.device->flush(0, 0, slot.mode.width, slot.mode.height);
    }

    // Returns true when the rescue chord was pressed (its keys are queued like
    // any other; the queue is discarded with the lease).
    bool drain(u32 device, u64 now_ns, usize rounds = input_drain_rounds)
    {
        auto& slot = inputs_[device];
        if (slot.deactivating)
        {
            return false;
        }
        bool chord = false;
        std::array<InputSample, input_drain_batch> records{};
        for (usize round = 0; round < rounds; ++round)
        {
            const auto polled = slot.device->poll(records);
            if (slot.device->lost_)
            {
                slot.device->lost_ = false;
                slot.dropped += static_cast<u32>(slot.count);
                slot.head = slot.count = 0;
                slot.modifiers = 0;
                slot.discarding = false;
                slot.lost_at = now_ns;
                slot.loss_pending = taker_ && taker_->takes();
                break;
            }
            if (!polled)
            {
                slot.discarding = false;
                break;
            }
            // Even a short nonempty poll may leave pre-lease records behind.
            if (slot.discarding)
            {
                continue;
            }
            const auto count = polled < records.size() ? polled : records.size();
            for (usize index = 0; index < count; ++index)
            {
                const auto& record = records[index].record;
                if (record.type == OK_INPUT_TYPE_KEY)
                {
                    const u8 bit = record.code == chord_left_ctrl || record.code == chord_right_ctrl ? 1
                                   : record.code == chord_left_alt || record.code == chord_right_alt ? 2
                                                                                                     : 0;
                    if (bit)
                    {
                        slot.modifiers = record.value ? (slot.modifiers | bit) : (slot.modifiers & ~bit);
                    }
                    if (record.code == chord_key && record.value == OK_INPUT_KEY_PRESSED && slot.modifiers == 3)
                    {
                        chord = true;
                    }
                }
                if (slot.count == slot.queue.size())
                {
                    slot.head = (slot.head + 1) % slot.queue.size();
                    --slot.count;
                    ++slot.dropped;
                }
                const auto tail = (slot.head + slot.count) % slot.queue.size();
                slot.origins[tail] = records[index].origin;
                auto& event = slot.queue[tail];
                event.timestamp_ns = now_ns;
                event.type = record.type;
                event.code = record.code;
                event.value = record.value;
                ++slot.count;
            }
            if (count < records.size())
            {
                break;
            }
        }
        return chord;
    }

    // A loss precedes any later records on its device.
    struct Head
    {
        u64 time{~u64{0}};
        u32 device{max_inputs};

        bool operator<(const Head& other) const
        {
            return time < other.time || (time == other.time && device < other.device);
        }
    };

    void hand_over()
    {
        std::array<std::array<InputAxis, 2>, max_inputs> axes{};
        std::array<bool, max_inputs> queried{};
        bool delivered = false;
        while (taker_)
        {
            Head first, next;
            for (u32 i = 0; i < max_inputs; ++i)
            {
                const auto& slot = inputs_[i];
                if (!slot.loss_pending && !slot.count)
                {
                    continue;
                }
                const Head head{slot.loss_pending ? slot.lost_at : slot.queue[slot.head].timestamp_ns, i};
                if (head < first)
                {
                    next = first;
                    first = head;
                }
                else if (head < next)
                {
                    next = head;
                }
            }
            const u32 index = first.device;
            if (index == max_inputs || (!delivered && !taker_->takes()))
            {
                break;
            }
            auto& slot = inputs_[index];
            if (slot.loss_pending)
            {
                slot.loss_pending = false;
                taker_->input_lost(index, first.time);
                delivered = true;
                continue;
            }
            // Bound one window-lock hold without changing the next winning head.
            usize count = 1;
            while (count < input_drain_batch && count < slot.count && slot.head + count < slot.queue.size()
                   && Head{slot.queue[slot.head + count].timestamp_ns, index} < next)
            {
                ++count;
            }
            if (!queried[index])
            {
                queried[index] = true;
                for (u32 code = 0; code < axes[index].size(); ++code)
                {
                    if (const auto axis = input_axis(index, code))
                    {
                        axes[index][code] = {axis.value().minimum, axis.value().maximum, axis.value().resolution};
                    }
                }
            }
            if (!taker_->input(index, {slot.queue.data() + slot.head, count}, axes[index]))
            {
                break;
            }
            delivered = true;
            slot.head = (slot.head + count) % slot.queue.size();
            slot.count -= count;
            slot.delivered += count;
        }
        if (delivered)
        {
            taker_->finish_input();
        }
    }

    Status retire_scanout(u32 index, u32& blanked)
    {
        auto& slot = scanouts_[index];
        if (slot.state == ScanoutState::blank)
        {
            // Some devices keep scanning their memory after deactivate.
            if (auto status = blank(slot); !status)
            {
                return status;
            }
            blanked |= 1U << index;
            slot.state = ScanoutState::deactivate;
        }
        if (auto status = slot.device->deactivate(); !status)
        {
            return status;
        }
        slot.state = ScanoutState::idle;
        reclaim_ = true;
        return {};
    }

    struct DeviceErrors
    {
        Status scanout{};
        Status input{};
    };

    DeviceErrors end_lease()
    {
        DeviceErrors result{};
        u32 blanked = 0;
        u32 pending = 0;
        for (u32 i = 0; i < max_scanouts; ++i)
        {
            auto& slot = scanouts_[i];
            if (slot.state == ScanoutState::active)
            {
                slot.state = ScanoutState::blank;
                if (auto status = retire_scanout(i, blanked); !status && result.scanout)
                {
                    result.scanout = status;
                }
            }
            if (slot.state == ScanoutState::blank)
            {
                pending |= 1U << i;
            }
        }
        for (auto& slot : inputs_)
        {
            if (slot.device)
            {
                const auto status = slot.device->deactivate();
                slot.deactivating = !status;
                if (!status && result.input)
                {
                    result.input = status;
                }
            }
        }
        for (auto& slot : scanouts_)
        {
            slot.pending_count = 0;
            slot.event_head = slot.event_count = 0;
        }
        holder_ = 0;
        recent_holder_.store(0, std::memory_order_relaxed);
        if (taker_)
        {
            taker_->seat_lost(pending, blanked != 0);
        }
        return result;
    }

    std::array<ScanoutSlot, max_scanouts> scanouts_{};
    std::array<InputSlot, max_inputs> inputs_{};
    std::array<BufferRecord, max_buffers> buffers_{};
    SeatPid holder_{0};
    std::atomic<uptr> recent_holder_{0}; // A word: 32-bit profiles have no wider atomic.
    InputTaker* taker_{nullptr};
    u64 generation_{0};
    bool reclaim_{false};
    SeatPid revocation_{0};
    std::array<Revocation, sched::max_processes> revocations_{};
    std::array<DisplayMask, sched::max_processes> revoked_displays_{};
    usize revocation_count_{};
};

// The kernel's seat0 (src/driver/display_seat.cpp).
[[nodiscard]] Seat& seat();

// Attaches a device a driver module published (ModuleDeviceClass::display with
// scanout_interface, ::input with input_interface): the kernel acquires it
// and holds the reference until the device is detached. Distribution boot
// glue decides which devices to attach and in which order; the attach order
// numbers /dev/displayN and /dev/input/eventN.
Result<u32> attach_module_scanout(std::string_view device);
Result<u32> attach_module_input(std::string_view device);

// After a lease ended: let the kernel rescue console show its own image again
// on the displays the lease holder used (ok_platform_display_reclaim). What
// did not finish stays recorded for settle_rescue_console (device.hpp).
void reclaim_rescue_console();

} // namespace ok::display
