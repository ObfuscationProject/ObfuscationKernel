// seat0, the display and input mechanism (docs/modules/display-input.md):
// device attachment, the seat lease, dumb buffer ownership and mmap offsets,
// present into a scanout across page boundaries, software vblank sequences and
// flip events, bounded input queues with drop counts, process retirement and
// the device filesystem nodes that follow attachment. Hosted model with fake
// devices and fake buffer pages; no syscall path, guest or hardware claim.
#include "ok/display/seat.hpp"
#include "ok/driver/qemu_virt/fw_cfg_write.hpp"
#include "ok/fs/devfs.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

using namespace ok;
static usize checks{};
#define CHECK(expression)                                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(expression))                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #expression);                                               \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

static bool reclaim_busy{};
static usize inspections{};

extern "C" Status ok_platform_display_settle(bool finish)
{
    if (!finish)
    {
        ++inspections;
    }
    return reclaim_busy ? Status::busy("hosted platform transfer") : Status{};
}

namespace
{
void rescue_dma()
{
    using namespace driver::qemu_virt;
    alignas(8) u32 halves[]{0xabcdef01, 0};
    fw_cfg_notify_mmio(reinterpret_cast<uptr>(halves), u32{0x12345678});
    CHECK(halves[0] == 0xabcdef01 && halves[1] == 0x78563412);
    u64 whole{};
    fw_cfg_notify_mmio(reinterpret_cast<uptr>(&whole), u64{0x1122334455667788});
    CHECK(whole == 0x8877665544332211);

    static usize barriers{};
    using Transfer = FwCfgTransfer<+[]() noexcept { ++barriers; }>;
    Transfer item;
    item.describe(0x29, 0x12345678, 28);
    Transfer::Access* held{};
    const auto submit = [&](Transfer::Access* access)
    {
        CHECK(barriers == 1 && access->control == std::byteswap(u32{0x290018}));
        held = access;
    };
    CHECK(item.restore(submit).code() == StatusCode::busy && barriers == 2);
    held->control = 0;
    CHECK(item.inspect() && barriers == 3);
    const auto complete = [](Transfer::Access* access)
    {
        CHECK(barriers == 4);
        access->control = 0;
    };
    CHECK(item.restore(complete) && barriers == 6);
}

// A firmware device that keeps a descriptor until told otherwise.
void rescue_transfer()
{
    using driver::qemu_virt::FwCfgWrite;
    static FwCfgWrite item;
    static const FwCfgWrite::Access* held{};
    static usize submissions{};
    static u32 answer{};
    const auto finish = [](u32 control) { const_cast<FwCfgWrite::Access*>(held)->control = std::byteswap(control); };
    const auto keep = [](const FwCfgWrite::Access* access)
    {
        held = access;
        ++submissions;
    };
    const auto complete = [](const FwCfgWrite::Access* access)
    {
        ++submissions;
        const_cast<FwCfgWrite::Access*>(access)->control = std::byteswap(answer);
    };
    item.describe(0x29, 0x1122334455667788, 28);
    CHECK(item.inspect() && item.settle(keep) && !submissions); // Nothing is owed yet.
    CHECK(item.restore(complete) && submissions == 1 && item.settle(complete) && submissions == 1);
    // Out of time: the descriptor is neither reused nor forgotten.
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 2);
    CHECK(held->control == std::byteswap(u32{0x290018}) && held->length == std::byteswap(u32{28}));
    CHECK(held->address == std::byteswap(u64{0x1122334455667788}));
    CHECK(item.inspect().code() == StatusCode::busy && item.settle(complete).code() == StatusCode::busy);
    CHECK(item.restore(complete).code() == StatusCode::busy && submissions == 2);
    // The late refusal ends the transfer. The picture is still owed.
    finish(FwCfgWrite::error);
    CHECK(item.inspect() && submissions == 2);
    answer = FwCfgWrite::error;
    CHECK(item.settle(complete).code() == StatusCode::io_error && submissions == 3 && item.inspect());
    answer = 0;
    CHECK(item.settle(complete) && submissions == 4 && item.settle(keep) && submissions == 4);
    // Either observer can collect a late success without submitting again.
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 5);
    finish(0);
    CHECK(item.inspect() && item.settle(keep) && submissions == 5);
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 6);
    finish(0);
    CHECK(item.settle(keep) && submissions == 6);
    // An earlier success cannot answer a newer request.
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 7);
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 7);
    finish(0);
    CHECK(item.inspect() && item.settle(complete) && submissions == 8);
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 9);
    item.forget();
    CHECK(item.inspect().code() == StatusCode::busy);
    finish(FwCfgWrite::error);
    CHECK(item.settle(keep) && submissions == 9);
    CHECK(item.restore(keep).code() == StatusCode::busy && submissions == 10);
    finish(FwCfgWrite::error);
    CHECK(item.inspect() && item.settle(complete) && submissions == 11);
    // An idle platform owes nothing.
    CHECK(display::settle_rescue_console(false) && display::settle_rescue_console(true));
}

constinit display::Seat constant_seat; // Kernel contract: no dynamic initializer.

class FakeScanout final : public display::ScanoutDevice
{
public:
    FakeScanout(u32 width, u32 height, u32 pitch, u32 refresh_mhz = 0)
        : mode_{width, height, pitch, refresh_mhz, false}
        , pixels_(pitch / 4 * height)
    {
    }

    display::ScanoutMode mode() const override
    {
        return mode_;
    }

    u32* framebuffer() override
    {
        return pixels_.data();
    }

    Status activate() override
    {
        ++activations;
        return activate_status;
    }

    Status flush(u32 x, u32 y, u32 width, u32 height) override
    {
        ++flushes;
        last_flush = {x, y, width, height};
        return flush_status;
    }

    Status deactivate() override
    {
        ++deactivations;
        return deactivate_status;
    }

    u32 pixel(u32 x, u32 y) const
    {
        return pixels_[y * (mode_.pitch / 4) + x];
    }

    usize activations{}, flushes{}, deactivations{};
    std::array<u32, 4> last_flush{};
    Status activate_status{};
    Status flush_status{};
    Status deactivate_status{};

private:
    display::ScanoutMode mode_;
    std::vector<u32> pixels_;
};

class FakeInput final : public display::InputDevice
{
public:
    u32 capabilities() const override
    {
        return (1u << OK_INPUT_TYPE_SYN) | (1u << OK_INPUT_TYPE_KEY) | (absolute ? 1u << OK_INPUT_TYPE_ABS : 0);
    }

    Result<display::InputAxis> axis(u16 code) const override
    {
        if (!absolute)
        {
            return InputDevice::axis(code);
        }
        ++queries;
        return display::InputAxis{0, 100, 0};
    }

    usize poll(std::span<display::InputSample> events) override
    {
        usize count = 0;
        while (count < events.size() && next < pending.size())
        {
            events[count++] = {pending[next++], display::InputOrigin::poll};
        }
        ++polls;
        return count;
    }

    void key(u16 code, i32 value)
    {
        pending.push_back({OK_INPUT_TYPE_KEY, code, value});
        pending.push_back({OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0});
    }

    Status activate() override
    {
        ++activations;
        return {};
    }

    Status deactivate() override
    {
        ++deactivations;
        return deactivate_status;
    }

    Status deactivate_status{};
    bool absolute{};
    mutable usize queries{};
    std::vector<display::InputRecord> pending;
    usize next{}, polls{}, activations{}, deactivations{};
};

// Buffer storage: one heap page vector per buffer, named by words[0].
std::vector<std::vector<std::byte>> pages;
usize released{};

Result<display::BufferStorage> allocate(usize length)
{
    pages.emplace_back(length);
    return display::BufferStorage{{pages.size(), length, 0}};
}

const std::byte* page_of(const display::BufferStorage& storage, usize index)
{
    auto& bytes = pages.at(storage.words[0] - 1);
    return index * display::buffer_page_size < bytes.size() ? bytes.data() + index * display::buffer_page_size
                                                            : nullptr;
}

Status release(const display::BufferStorage&)
{
    ++released;
    return {};
}

void put(const display::BufferRecord& buffer, u32 x, u32 y, u32 value)
{
    std::memcpy(pages.at(buffer.storage.words[0] - 1).data() + usize{y} * buffer.pitch + x * 4u, &value, 4);
}

auto alive_set(std::vector<display::SeatPid> live)
{
    return [live](display::SeatPid pid)
    {
        for (auto value : live)
        {
            if (value == pid)
            {
                return true;
            }
        }
        return false;
    };
}

void devices_and_lease(display::Seat& seat, FakeScanout& scanout, FakeInput& input)
{
    CHECK(!seat.has_scanout(0) && seat.scanout_count() == 0);
    CHECK(seat.add_scanout(scanout, "virtio-gpu0").value() == 0);
    CHECK(seat.add_input(input, "virtio-input0").value() == 0);
    CHECK(seat.scanout_name(0) == "virtio-gpu0" && seat.input_name(0) == "virtio-input0");
    FakeScanout broken(0, 0, 0);
    CHECK(seat.add_scanout(broken, "broken").status().code() == StatusCode::invalid_argument);

    auto info = seat.display_info(0);
    CHECK(info && info.value().size == sizeof(ok_display_info) && info.value().version == OK_DISPLAY_UAPI_VERSION);
    CHECK(info.value().mode_count == 1 && info.value().modes[0].width == 100 && info.value().modes[0].height == 40);
    CHECK(info.value().modes[0].refresh_mhz == display::default_refresh_mhz);
    CHECK(info.value().modes[0].flags == OK_DISPLAY_MODE_SOFTWARE_VBLANK);
    CHECK(std::string_view{info.value().name} == "virtio-gpu0");
    CHECK(seat.display_info(1).status().code() == StatusCode::no_device);
    CHECK(seat.set_mode(10, 0, 0, 0).code() == StatusCode::denied && !seat.set_mode(10, 0, 1, 0));

    // One holder at a time; a dead holder's lease is reclaimed.
    CHECK(seat.acquire(0, alive_set({})).status().code() == StatusCode::invalid_argument);
    CHECK(seat.acquire(10, alive_set({10, 11})).value() == 1);
    CHECK(seat.acquire(10, alive_set({10, 11})).value() == 1); // Idempotent for the holder.
    CHECK(seat.acquire(11, alive_set({10, 11})).status().code() == StatusCode::busy);
    CHECK(seat.release(11).code() == StatusCode::denied);
    CHECK(seat.acquire(11, alive_set({11})).value() == 2 && seat.holds(11) && !seat.holds(10));
    CHECK(seat.release(11) && !seat.holds(11) && seat.holder() == 0);
    CHECK(!seat.take_reclaim()); // Nothing was activated.
}

void buffers(display::Seat& seat)
{
    CHECK(seat.reserve_buffer(10, 1, 10, 10, OK_DISPLAY_FORMAT_XRGB8888, 0).status().code() == StatusCode::no_device);
    CHECK(
        seat.reserve_buffer(10, 0, 101, 10, OK_DISPLAY_FORMAT_XRGB8888, 0).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        seat.reserve_buffer(10, 0, 10, 10, OK_DISPLAY_FORMAT_ARGB8888, 0).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        seat.reserve_buffer(10, 0, 10, 10, OK_DISPLAY_FORMAT_XRGB8888, 1).status().code()
        == StatusCode::invalid_argument
    );
    auto reserved = seat.reserve_buffer(10, 0, 100, 40, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(reserved && reserved.value()->handle == 1 && reserved.value()->pitch == 400);
    CHECK(reserved.value()->length == 16384); // 16000 bytes in whole pages.
    // A reservation is invisible until committed and reusable when cancelled.
    CHECK(seat.owned_buffer(10, 0, 1).status().code() == StatusCode::invalid_argument);
    seat.cancel_buffer(*reserved.value());
    reserved = seat.reserve_buffer(10, 0, 100, 40, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(reserved && reserved.value()->handle == 1);
    CHECK(seat.commit_buffer(*reserved.value(), allocate(reserved.value()->length).value()));
    CHECK(seat.commit_buffer(*reserved.value(), {}).code() == StatusCode::invalid_argument);
    CHECK(seat.buffers_on(0) == 1 && seat.display_info(0).value().buffers == 1);

    // Only the owner names, maps or destroys it; offsets are 16 MiB windows.
    CHECK(display::Seat::offset_of(1) == display::buffer_offset_stride);
    CHECK(seat.owned_buffer(10, 0, 1) && seat.owned_buffer(11, 0, 1).status().code() == StatusCode::denied);
    CHECK(seat.mapped_buffer(10, 0, display::buffer_offset_stride, 16384));
    CHECK(
        seat.mapped_buffer(10, 0, display::buffer_offset_stride, 16385).status().code() == StatusCode::invalid_argument
    );
    CHECK(
        seat.mapped_buffer(10, 0, display::buffer_offset_stride + 4096, 4096).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(seat.mapped_buffer(11, 0, display::buffer_offset_stride, 4096).status().code() == StatusCode::denied);
    CHECK(seat.destroy_buffer(11, 0, 1, release).code() == StatusCode::denied && released == 0);

    // The table bounds the system's buffers.
    for (usize index = 1; index < display::max_buffers; ++index)
    {
        auto more = seat.reserve_buffer(12, 0, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0);
        CHECK(more && seat.commit_buffer(*more.value(), allocate(more.value()->length).value()));
    }
    CHECK(
        seat.reserve_buffer(12, 0, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0).status().code() == StatusCode::system_file_limit
    );
    CHECK(seat.retire(12, release) && released == display::max_buffers - 1 && seat.buffer_count() == 1);
}

void vblank_limits()
{
    const auto check = [](u32 rate, u64 last, u64 timestamp)
    {
        display::Seat seat;
        FakeScanout scanout(1, 1, 4, rate);
        CHECK(seat.add_scanout(scanout, "limits"));
        CHECK(seat.sequence_at(0, ~u64{0}) == last);
        const auto deadline = seat.deadline_of(0, last);
        CHECK(deadline && deadline.value() == timestamp);
        CHECK(seat.sequence_at(0, timestamp - 1) == last - 1 && seat.sequence_at(0, timestamp) == last);
        for (const u64 sequence : {last + 1, u64{1} << 63, ~u64{0}})
        {
            CHECK(seat.deadline_of(0, sequence).status().code() == StatusCode::overflow);
        }
    };
    check(60000, 1'106'804'644'422, 18'446'744'073'700'000'000ull);
    check(59940, 1'105'697'839'778, 18'446'744'073'707'040'374ull);
    check(~u32{0}, 79'228'162'495'817'593, 18'446'744'073'709'551'495ull);
}

void present_and_vblank(display::Seat& seat, FakeScanout& scanout)
{
    const auto& buffer = *seat.owned_buffer(10, 0, 1).value();
    // Row 10 starts at 4000 and crosses the first page boundary at 4096.
    put(buffer, 0, 0, 0x00112233u);
    put(buffer, 23, 10, 0x00445566u);
    put(buffer, 24, 10, 0x00778899u);
    put(buffer, 99, 39, 0x00abcdefu);
    constexpr u64 now = 1'000'000'000ull;
    CHECK(seat.present(10, 0, 1, 0, now, page_of).status().code() == StatusCode::denied); // No lease.
    CHECK(seat.acquire(10, alive_set({10})));
    CHECK(seat.present(10, 0, 1, 4, now, page_of).status().code() == StatusCode::invalid_argument);
    CHECK(seat.present(10, 0, 2, 0, now, page_of).status().code() == StatusCode::invalid_argument);
    CHECK(seat.present(10, 0, 1, 0, ~u64{0}, page_of).status().code() == StatusCode::overflow);
    CHECK(!scanout.activations && !scanout.flushes && !seat.presents(0));
    auto presented = seat.present(10, 0, 1, OK_DISPLAY_PRESENT_EVENT, now, page_of);
    CHECK(presented && scanout.activations == 1 && scanout.flushes == 2 && seat.active(0));
    CHECK(scanout.pixel(0, 0) == 0x00112233u && scanout.pixel(23, 10) == 0x00445566u);
    CHECK(scanout.pixel(24, 10) == 0x00778899u && scanout.pixel(99, 39) == 0x00abcdefu);
    CHECK((scanout.last_flush == std::array<u32, 4>{0, 0, 100, 40}));
    // At 60 Hz the 60th boundary is exactly one second.
    CHECK(seat.sequence_at(0, now - 1) == 59 && seat.sequence_at(0, now) == 60);
    CHECK(presented.value().sequence == 61 && presented.value().deadline_ns == 1'016'666'667);
    CHECK(!seat.display_readable(10, 0, 1'016'666'666));
    CHECK(seat.next_display_deadline(0) == 1'016'666'667);
    CHECK(seat.present(10, 0, 1, 0, now, page_of) && scanout.activations == 1 && seat.presents(0) == 2);

    std::array<ok_display_event, 4> events{};
    CHECK(seat.read_display_events(11, 0, now, events).status().code() == StatusCode::denied);
    CHECK(seat.read_display_events(10, 0, now, events).status().code() == StatusCode::would_block);
    auto read = seat.read_display_events(10, 0, presented.value().deadline_ns, events);
    CHECK(read && read.value() == 1 && events[0].type == OK_DISPLAY_EVENT_VBLANK);
    CHECK(events[0].sequence == presented.value().sequence && events[0].timestamp_ns == presented.value().deadline_ns);
    CHECK(events[0].data == 1 && events[0].size == sizeof(ok_display_event));
    CHECK(
        seat.read_display_events(10, 0, presented.value().deadline_ns, events).status().code()
        == StatusCode::would_block
    );
    // Unread flips are bounded.
    for (usize index = 0; index < display::display_event_capacity; ++index)
    {
        CHECK(seat.present(10, 0, 1, OK_DISPLAY_PRESENT_EVENT, now, page_of));
    }
    const auto flushes = scanout.flushes;
    const auto presents = seat.presents(0);
    put(buffer, 0, 0, 0x00ffffff);
    CHECK(seat.present(10, 0, 1, OK_DISPLAY_PRESENT_EVENT, now, page_of).status().code() == StatusCode::would_block);
    CHECK(scanout.pixel(0, 0) == 0x00112233u && scanout.flushes == flushes && seat.presents(0) == presents);

    // Ending the lease deactivates the scanout and asks for the rescue console.
    CHECK(seat.release(10) && scanout.deactivations == 1 && !seat.active(0) && seat.take_reclaim());
    CHECK(!seat.take_reclaim());
    CHECK(seat.read_display_events(10, 0, now * 2, events).status().code() == StatusCode::denied);

    // The next lease can start before firmware returns the old descriptor.
    CHECK(seat.acquire(10, alive_set({10})));
    reclaim_busy = true;
    const auto before = inspections, reacquire_flushes = scanout.flushes;
    CHECK(seat.present(10, 0, 1, OK_DISPLAY_PRESENT_EVENT, now, page_of).status().code() == StatusCode::busy);
    CHECK(!seat.active(0) && scanout.activations == 1 && scanout.flushes == reacquire_flushes);
    reclaim_busy = false;
    CHECK(seat.present(10, 0, 1, 0, now, page_of) && scanout.activations == 2);
    CHECK(seat.present(10, 0, 1, 0, now, page_of) && inspections == before + 2);
    CHECK(seat.release(10) && seat.take_reclaim());
}

// Key events as the OS burst gate sends them: event n presses (even n) or
// releases (odd n) letter n / 2, each followed by its SYN report.
void send_keys(FakeInput& input, usize first, usize count)
{
    static constexpr std::array<u16, 26> letters{30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
                                                 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44};
    for (usize n = first; n < first + count; ++n)
    {
        input.key(letters[(n / 2) % letters.size()], n % 2 ? OK_INPUT_KEY_RELEASED : OK_INPUT_KEY_PRESSED);
    }
}

// Reads the lease holder's queue dry in 64-record chunks, as the runtime's
// read path copies it out.
std::vector<ok_input_event> read_all(display::Seat& seat, display::SeatPid pid, u64 now)
{
    std::vector<ok_input_event> got;
    std::array<ok_input_event, 64> chunk{};
    for (;;)
    {
        auto read = seat.read_input(pid, 0, now, chunk);
        if (!read)
        {
            CHECK(read.status().code() == StatusCode::would_block);
            return got;
        }
        got.insert(got.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(read.value()));
    }
}

// The records read equal the records the device produced from `from` on.
bool in_order(const std::vector<ok_input_event>& got, const FakeInput& input, usize from)
{
    if (from + got.size() != input.pending.size())
    {
        return false;
    }
    for (usize index = 0; index < got.size(); ++index)
    {
        const auto& sent = input.pending[from + index];
        if (got[index].type != sent.type || got[index].code != sent.code || got[index].value != sent.value)
        {
            return false;
        }
    }
    return true;
}

void input_burst_and_overflow(display::Seat& seat, FakeInput& input)
{
    constexpr usize pass_records = display::input_drain_rounds * display::input_drain_batch;
    CHECK(seat.holds(20) && seat.input_dropped(0) == 0);
    // A 100-key burst (200 records) taken by service passes before the holder
    // reads is kept whole and in order.
    auto start = input.pending.size();
    send_keys(input, 0, 100);
    CHECK(input.pending.size() - start == 200 && 200 <= pass_records);
    CHECK(seat.service(100) == 0 && seat.service(101) == 0);
    auto info = seat.input_info(0);
    CHECK(info && info.value().queued == 200 && info.value().dropped == 0);
    auto got = read_all(seat, 20, 102);
    CHECK(got.size() == 200 && in_order(got, input, start) && seat.input_dropped(0) == 0);
    // Two bursts back to back still fit: the queue holds two full passes.
    start = input.pending.size();
    send_keys(input, 0, 200);
    CHECK(seat.service(110) == 0 && seat.service(111) == 0);
    got = read_all(seat, 20, 112);
    CHECK(got.size() == 400 && in_order(got, input, start) && seat.input_dropped(0) == 0);
    // Overflow past the capacity drops the oldest records first and counts
    // them; a pass takes at most pass_records from the device.
    constexpr usize extra = 20;
    start = input.pending.size();
    send_keys(input, 0, (display::input_queue_capacity + extra) / 2);
    CHECK(seat.service(120) == 0);
    info = seat.input_info(0);
    CHECK(info && info.value().queued == pass_records && info.value().dropped == 0);
    CHECK(seat.service(121) == 0);
    info = seat.input_info(0);
    CHECK(info && info.value().queued == display::input_queue_capacity && info.value().dropped == 0);
    CHECK(seat.service(122) == 0 && input.next == input.pending.size());
    info = seat.input_info(0);
    CHECK(info && info.value().queued == display::input_queue_capacity && info.value().dropped == extra);
    got = read_all(seat, 20, 123);
    CHECK(got.size() == display::input_queue_capacity && in_order(got, input, start + extra));
    CHECK(seat.input_dropped(0) == extra);
    // A read drains what the passes left in the device, dropping the oldest.
    start = input.pending.size();
    send_keys(input, 0, display::input_queue_capacity / 2 + 1);
    CHECK(seat.service(130) == 0 && seat.service(131) == 0);
    CHECK(seat.input_dropped(0) == extra);
    got = read_all(seat, 20, 132);
    CHECK(
        got.size() == display::input_queue_capacity && seat.input_dropped(0) == extra + 2
        && in_order(got, input, start + 2)
    );
}

void input_queues(display::Seat& seat, FakeInput& input)
{
    std::array<ok_input_event, 8> events{};
    // Events from before the lease belong to nobody.
    input.key(OK_INPUT_KEY_ESC, 1);
    CHECK(seat.read_input(20, 0, 5, events).status().code() == StatusCode::denied);
    const auto activations = input.activations, deactivations = input.deactivations;
    CHECK(seat.acquire(20, alive_set({20})) && input.activations == activations + 1);
    CHECK(seat.read_input(20, 0, 5, events).status().code() == StatusCode::would_block);
    input.key(OK_INPUT_KEY_A, OK_INPUT_KEY_PRESSED);
    input.key(OK_INPUT_KEY_A, OK_INPUT_KEY_RELEASED);
    auto read = seat.read_input(20, 0, 77, events);
    CHECK(read && read.value() == 4);
    CHECK(events[0].type == OK_INPUT_TYPE_KEY && events[0].code == OK_INPUT_KEY_A && events[0].value == 1);
    CHECK(events[1].type == OK_INPUT_TYPE_SYN && events[2].value == 0 && events[3].timestamp_ns == 77);
    CHECK(seat.read_input(20, 1, 5, events).status().code() == StatusCode::no_device);
    input_burst_and_overflow(seat, input);
    auto info = seat.input_info(0);
    CHECK(
        info && info.value().queue_capacity == display::input_queue_capacity
        && info.value().version == OK_INPUT_UAPI_VERSION
    );
    CHECK(info.value().capabilities == ((1u << OK_INPUT_TYPE_SYN) | (1u << OK_INPUT_TYPE_KEY)));
    CHECK(std::string_view{info.value().name} == "virtio-input0");
    // Retirement ends the lease and destroys the holder's buffers only.
    const auto before = released;
    auto other = seat.reserve_buffer(20, 0, 2, 2, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(other && seat.commit_buffer(*other.value(), allocate(other.value()->length).value()));
    CHECK(seat.retire(20, release) && !seat.holds(20) && released == before + 1);
    CHECK(input.deactivations == deactivations + 1);
    CHECK(seat.owned_buffer(10, 0, 1)); // Process 10's buffer survives.
    CHECK(seat.retire(10, release) && seat.buffer_count() == 0);
}

void readiness_and_revocation(display::Seat& seat, FakeScanout& scanout, FakeInput& input)
{
    std::array<ok_display_event, 4> events{};
    auto reserved = seat.reserve_buffer(30, 0, 8, 8, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(reserved && seat.commit_buffer(*reserved.value(), allocate(reserved.value()->length).value()));
    const auto handle = reserved.value()->handle;
    CHECK(seat.acquire(30, alive_set({30})));
    constexpr u64 now = 5'000'000'000ull;
    CHECK(!seat.display_readable(30, 0, now) && seat.next_display_deadline(0) == 0);
    auto flip = seat.present(30, 0, handle, OK_DISPLAY_PRESENT_EVENT, now, page_of);
    CHECK(flip && seat.next_display_deadline(0) == flip.value().deadline_ns);
    CHECK(!seat.display_readable(30, 0, now) && seat.display_readable(30, 0, flip.value().deadline_ns));
    CHECK(seat.display_readable(31, 0, now)); // Not the holder: its read returns at once.
    // The service pass fills input queues without a read.
    CHECK(!seat.input_readable(30, 0));
    input.key(OK_INPUT_KEY_A, OK_INPUT_KEY_PRESSED);
    CHECK(seat.service(now) == 0 && seat.input_readable(30, 0));
    // Ctrl+Alt+Backspace on a seat device revokes the lease in the pass.
    const auto deactivations = scanout.deactivations, input_deactivations = input.deactivations;
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_left_ctrl, 1});
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_right_alt, 1});
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_key, 1});
    CHECK(seat.service(now + 1) == 30 && !seat.holds(30) && seat.revocation_pending(30, 0));
    CHECK(seat.take_revocation() == 30 && seat.take_revocation() == 0);
    CHECK(scanout.deactivations == deactivations + 1 && input.deactivations == input_deactivations + 1);
    CHECK(seat.take_reclaim());
    // One LEASE_REVOKED for the former holder, then EACCES like anyone else.
    CHECK(seat.display_readable(30, 0, now));
    auto read = seat.read_display_events(30, 0, now + 2, events);
    CHECK(
        read && read.value() == 1 && events[0].type == OK_DISPLAY_EVENT_LEASE_REVOKED
        && events[0].timestamp_ns == now + 1
    );
    CHECK(seat.read_display_events(30, 0, now + 3, events).status().code() == StatusCode::denied);
    CHECK(seat.present(30, 0, handle, 0, now, page_of).status().code() == StatusCode::denied);
    CHECK(seat.read_display_events(31, 0, now, events).status().code() == StatusCode::denied);
    // Without a holder there is nothing to revoke.
    CHECK(seat.service(now) == 0 && seat.revoke(now) == 0);
    CHECK(seat.acquire(32, alive_set({32})) && !seat.revocation_pending(30, 0));
    // Modifiers released before the key: no chord.
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_left_ctrl, 1});
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_left_alt, 1});
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_left_alt, 0});
    input.pending.push_back({OK_INPUT_TYPE_KEY, display::chord_key, 1});
    CHECK(seat.service(now) == 0 && seat.holds(32));
    CHECK(seat.retire(32, release) && seat.retire(30, release));

    // A deferred blank must not hide a failure to release storage.
    CHECK(seat.acquire(33, alive_set({33})));
    auto last = seat.reserve_buffer(33, 0, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(last && seat.commit_buffer(*last.value(), allocate(last.value()->length).value()));
    CHECK(seat.present(33, 0, last.value()->handle, 0, now, page_of));
    scanout.flush_status = Status::io_error("blank");
    CHECK(seat.release(33).code() == StatusCode::io_error && !seat.holder() && seat.retirement_pending());
    // Its picture can still be seen: a former holder can ask until it is gone.
    CHECK(seat.release(33).code() == StatusCode::would_block);
    CHECK(!seat.service(now) && seat.release(33).code() == StatusCode::would_block);
    scanout.flush_status = {};
    CHECK(!seat.service(now) && !seat.retirement_pending());
    CHECK(seat.release(33).code() == StatusCode::denied);
    CHECK(seat.acquire(33, alive_set({33})));
    CHECK(seat.present(33, 0, last.value()->handle, 0, now, page_of));
    scanout.flush_status = Status::io_error("blank");
    Status deferred{};
    const auto retired = seat.retire(33, [](const auto&) { return Status::fault("storage"); }, &deferred);
    CHECK(retired.code() == StatusCode::fault && deferred.code() == StatusCode::io_error);
    scanout.flush_status = {};
    CHECK(!seat.service(now) && !seat.retirement_pending());
}

void successive_revocations()
{
    display::Seat seat;
    FakeScanout first(1, 1, 4), second(1, 1, 4);
    CHECK(seat.add_scanout(first, "first") && seat.add_scanout(second, "second"));
    const auto alive = alive_set({1, 2, 3});
    CHECK(seat.acquire(1, alive) && seat.revoke(100) == 1);
    CHECK(seat.acquire(2, alive) && seat.revoke(200) == 2);
    CHECK(seat.acquire(3, alive));
    ok_display_event event{};
    CHECK(seat.revocation_pending(1, 0) && seat.revocation_pending(2, 0) && !seat.revocation_pending(3, 0));
    CHECK(seat.read_display_events(1, 0, 300, {&event, 1}) && event.timestamp_ns == 100);
    CHECK(!seat.revocation_pending(1, 0) && seat.revocation_pending(1, 1));
    CHECK(seat.read_display_events(1, 0, 300, {&event, 1}).status().code() == StatusCode::denied);
    CHECK(seat.retire(1, release) && !seat.revocation_pending(1, 1));
    CHECK(seat.read_display_events(2, 1, 300, {&event, 1}) && event.timestamp_ns == 200);
    CHECK(seat.release(3) && seat.acquire(2, alive) && seat.display_readable(2, 0, 300));
    CHECK(seat.read_display_events(2, 0, 300, {&event, 1}) && !seat.display_readable(2, 0, 300));
    CHECK(seat.release(2));

    // Fill every process slot, then retire a reader while the last has one display left.
    constexpr display::SeatPid base = u64{1} << 40;
    constexpr auto last = base + sched::max_processes;
    constexpr auto middle = base + sched::max_processes / 2;
    for (auto pid = base + 1; pid <= last; ++pid)
    {
        CHECK(seat.acquire(pid, alive) && seat.revoke(pid + 1) == pid);
    }
    CHECK(seat.read_display_events(last, 1, last + 2, {&event, 1}) && event.timestamp_ns == last + 1);
    CHECK(seat.retire(middle, release));
    CHECK(!seat.revocation_pending(middle, 0) && !seat.revocation_pending(last, 1));
    CHECK(seat.acquire(middle, alive) && seat.revoke(last + 3) == middle);
    CHECK(seat.acquire(middle, alive) && seat.revoke(last + 4) == middle);
    for (auto pid = base + 1; pid <= last; ++pid)
    {
        const auto at = pid == middle ? last + 4 : pid + 1;
        CHECK(seat.read_display_events(pid, 0, last + 5, {&event, 1}) && event.timestamp_ns == at);
        if (pid != last)
        {
            CHECK(seat.read_display_events(pid, 1, last + 5, {&event, 1}) && event.timestamp_ns == at);
        }
        CHECK(!seat.revocation_pending(pid, 0) && !seat.revocation_pending(pid, 1));
    }
    CHECK(sizeof(display::Seat) <= 23 * 4096);
}

void successive_leases()
{
    for (const unsigned failures : {1U, 2U, 3U})
    {
        display::Seat seat;
        FakeScanout first(1, 1, 4), second(1, 1, 4);
        CHECK(seat.add_scanout(first, "first") && seat.add_scanout(second, "second"));
        const auto buffer = [&](u32 owner, u32 display)
        {
            auto reserved = seat.reserve_buffer(owner, display, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0);
            CHECK(reserved && seat.commit_buffer(*reserved.value(), allocate(4096).value()));
            put(*reserved.value(), 0, 0, owner);
            return reserved.value()->handle;
        };
        const auto alive = alive_set({1, 2});
        CHECK(seat.acquire(1, alive));
        CHECK(seat.present(1, 0, buffer(1, 0), 0, 0, page_of));
        CHECK(seat.present(1, 1, buffer(1, 1), 0, 0, page_of));
        const bool stall_blank = failures & 1;
        const bool stall_stop = failures & 2;
        if (stall_blank)
        {
            first.flush_status = Status::io_error("blank");
        }
        if (stall_stop)
        {
            first.deactivate_status = Status::io_error("stop");
        }
        Status device{};
        CHECK(seat.retire(1, release, &device) && !device && seat.retirement_pending());
        CHECK(first.deactivations == (stall_blank ? 0U : 1U) && seat.active(0));
        CHECK(!seat.active(1) && second.deactivations == 1 && !seat.take_reclaim());
        CHECK(seat.acquire(2, alive));
        const auto handle = buffer(2, 0);
        const auto refused = [&]
        {
            const auto calls = first.flushes + first.activations + first.deactivations;
            const auto never = [](const auto&, usize) -> const std::byte* { std::abort(); };
            CHECK(
                seat.present(2, 0, handle, OK_DISPLAY_PRESENT_EVENT, 1, never).status().code()
                == StatusCode::would_block
            );
            CHECK(seat.set_mode(2, 0, 0, 1).code() == StatusCode::would_block);
            CHECK(seat.presents(0) == 1 && !seat.next_display_deadline(0) && seat.active(0));
            CHECK(first.flushes + first.activations + first.deactivations == calls);
        };
        refused();
        CHECK(seat.present(2, 1, buffer(2, 1), 0, 1, page_of) && second.pixel(0, 0) == 2);
        const auto other = second.flushes;
        CHECK(!seat.service(2) && !seat.take_reclaim());
        refused();
        CHECK(first.deactivations == (stall_blank ? 0U : 2U));
        first.flush_status = {};
        if (stall_stop)
        {
            CHECK(!seat.service(3) && seat.retirement_pending());
            refused();
        }
        const auto flushed = first.flushes;
        first.deactivate_status = {};
        CHECK(!seat.service(4) && !seat.retirement_pending() && !seat.active(0));
        CHECK(first.flushes == flushed + (stall_stop ? 0U : 1U));
        CHECK(second.flushes == other && second.pixel(0, 0) == 2 && !seat.take_reclaim());
        CHECK(seat.present(2, 0, handle, OK_DISPLAY_PRESENT_EVENT, 5, page_of));
        CHECK(first.pixel(0, 0) == 2 && seat.presents(0) == 2 && seat.next_display_deadline(0));
        CHECK(seat.retire(2, release) && seat.take_reclaim());
    }
}

void input_retirement()
{
    display::Seat seat;
    FakeInput first, second;
    CHECK(seat.add_input(first, "first") && seat.add_input(second, "second"));
    CHECK(seat.acquire(1, alive_set({1})));
    first.deactivate_status = Status::io_error("controller busy");
    Status scanout{}, input{};
    CHECK(seat.retire(1, release, &scanout, &input) && scanout && !input && seat.retirement_pending());
    CHECK(!seat.service(1) && first.deactivations == 2 && second.deactivations == 1);
    first.key(30, 1);
    CHECK(seat.acquire(2, alive_set({2})) && first.activations == 1 && second.activations == 2);
    std::array<ok_input_event, 2> raw{};
    CHECK(seat.read_input(2, 0, 2, raw).status().code() == StatusCode::would_block);
    first.deactivate_status = {};
    CHECK(!seat.service(3) && !seat.retirement_pending() && first.activations == 2);
    CHECK(!seat.input_readable(2, 0) && first.deactivations == 3 && second.deactivations == 1);
    first.key(31, 1);
    CHECK(seat.read_input(2, 0, 4, raw).value() == 2 && raw[0].code == 31);
    CHECK(seat.release(2));
}

void discard_backlog()
{
    display::Seat seat;
    FakeInput input;
    CHECK(seat.add_input(input, "keyboard"));
    send_keys(input, 0, 700);
    input.key(display::chord_left_ctrl, 1);
    input.key(display::chord_left_alt, 1);
    input.key(display::chord_key, 1);
    CHECK(seat.acquire(1, alive_set({1})) && input.polls == 64);
    CHECK(!seat.service(1) && input.polls == 64 + display::input_drain_rounds && !seat.input_readable(1, 0));
    std::array<ok_input_event, 4> raw{};
    CHECK(seat.read_input(1, 0, 2, raw).status().code() == StatusCode::would_block && seat.holds(1));
    CHECK(input.next == input.pending.size() && !seat.input_dropped(0));
    input.key(31, 1);
    CHECK(seat.read_input(1, 0, 3, raw).value() == 2 && raw[0].code == 31 && raw[0].timestamp_ns == 3);
}

// An absolute device: two axes with their own ranges, one the driver got wrong.
class TabletInput final : public display::InputDevice
{
public:
    u32 capabilities() const override
    {
        return kinds;
    }

    usize poll(std::span<display::InputSample>) override
    {
        return 0;
    }

    Result<display::InputAxis> axis(u16 code) const override
    {
        if (code == OK_INPUT_ABS_X)
        {
            return display::InputAxis{0, 32767, 0};
        }
        if (code == OK_INPUT_ABS_Y)
        {
            return display::InputAxis{-100, 4000, 12};
        }
        if (code == 2)
        {
            return display::InputAxis{7, 7, 0};
        }
        return Status::not_found("axis");
    }

    u32 kinds{(1u << OK_INPUT_TYPE_SYN) | (1u << OK_INPUT_TYPE_ABS)};
};

// The compositor leaves between readiness and delivery.
struct Leaving final : display::InputTaker
{
    bool connected{true};
    usize accept{};
    usize batches{};
    std::vector<u16> codes;

    void finish_input() override
    {
        ++batches;
    }

    bool takes() override
    {
        return connected;
    }

    bool input(u32, std::span<const ok_input_event> events, const std::array<display::InputAxis, 2>&) override
    {
        CHECK(events.size() <= display::input_drain_batch);
        if (accept)
        {
            --accept;
            for (const auto& event : events)
            {
                if (event.type == OK_INPUT_TYPE_KEY)
                {
                    codes.push_back(event.code);
                }
            }
            return true;
        }
        connected = false;
        return false;
    }

    void seat_lost(u32, bool) override
    {
    }

    u64 blanks(u64) override
    {
        return 0;
    }

    void retirement_blanked(u32) override
    {
    }

    void input_lost(u32, u64) override
    {
    }

    void blanked(u64, bool) override
    {
    }

    Result<bool> begin_present(u32, u32) override
    {
        return true;
    }

    void presented(u32, u32) override
    {
    }
};

void merged_spans()
{
    display::Seat seat;
    FakeInput first, second;
    first.absolute = second.absolute = true;
    CHECK(seat.add_input(first, "first") && seat.add_input(second, "second"));
    CHECK(seat.acquire(42, alive_set({42})));
    for (u16 code = 30; code < 36; ++code)
    {
        first.key(code, 1);
        if (code == 32)
        {
            second.key(42, 1);
        }
        CHECK(!seat.service(code));
    }
    Leaving taker;
    seat.set_input_taker(taker);
    taker.accept = 3;
    CHECK(!seat.service(40) && taker.connected && !taker.accept && taker.batches == 1);
    CHECK((taker.codes == std::vector<u16>{30, 31, 32, 42, 33, 34, 35}));
    CHECK(first.queries == 2 && second.queries == 2);
    send_keys(first, 0, 100);
    second.key(42, 1);
    taker.accept = 14;
    CHECK(!seat.service(41) && taker.connected && !taker.accept && taker.batches == 2);
    CHECK(taker.codes.size() == 108 && taker.codes.back() == 42);
    CHECK(first.queries == 4 && second.queries == 4);
    CHECK(seat.release(42));
}

void declined_input()
{
    display::Seat seat;
    FakeInput input;
    Leaving taker;
    CHECK(seat.add_input(input, "keys") && seat.acquire(42, alive_set({42})));
    seat.set_input_taker(taker);
    input.key(30, 1);
    CHECK(!seat.service(123) && !taker.connected);
    CHECK(seat.input_readable(42, 0) && seat.input_info(0).value().queued == 2);
    std::array<ok_input_event, 2> raw{};
    CHECK(seat.read_input(42, 0, 124, raw).value() == 2 && raw[0].code == 30 && raw[0].timestamp_ns == 123);
    taker.connected = true;
    input.key(30, 0);
    CHECK(seat.read_input(42, 0, 125, raw).value() == 2 && raw[0].value == 0 && !taker.connected);
    // The next handover spans the end of the ring. Decline the last
    // device's batch after accepting earlier timestamps on both devices.
    FakeInput second;
    CHECK(seat.add_input(second, "other"));
    send_keys(input, 0, display::input_queue_capacity / 2 - 3);
    CHECK(read_all(seat, 42, 126).size() == display::input_queue_capacity - 6);
    second.key(42, 1);
    CHECK(!seat.service(127));
    input.key(30, 1);
    input.key(31, 1);
    second.key(42, 0);
    CHECK(!seat.service(128));
    taker.connected = true;
    taker.accept = 3;
    CHECK(!seat.service(129) && !taker.connected && (taker.codes == std::vector<u16>{42, 30, 31}));
    CHECK(taker.batches == 1);
    CHECK(!seat.input_readable(42, 0) && seat.read_input(42, 1, 130, raw).value() == 2);
    CHECK(raw[0].code == 42 && !raw[0].value && raw[0].timestamp_ns == 128);
    CHECK(seat.release(42));
}

void axes()
{
    display::Seat seat;
    FakeInput keyboard;
    TabletInput tablet;
    CHECK(seat.add_input(keyboard, "keyboard0").value() == 0 && seat.add_input(tablet, "tablet0").value() == 1);
    // No lease is needed; the record names the axis it answers for.
    auto x = seat.input_axis(1, OK_INPUT_ABS_X), y = seat.input_axis(1, OK_INPUT_ABS_Y);
    CHECK(x && x.value().size == sizeof(ok_input_axis_info) && x.value().axis == OK_INPUT_ABS_X);
    CHECK(x && x.value().minimum == 0 && x.value().maximum == 32767 && x.value().resolution == 0);
    CHECK(
        y && y.value().axis == OK_INPUT_ABS_Y && y.value().minimum == -100 && y.value().maximum == 4000
        && y.value().resolution == 12
    );
    CHECK(y && !y.value().reserved[0] && !y.value().reserved[1] && !y.value().reserved[2]);
    // Unknown axes, an empty range and codes no driver sees are not_found.
    CHECK(seat.input_axis(1, 2).status().code() == StatusCode::not_found);
    CHECK(seat.input_axis(1, 3).status().code() == StatusCode::not_found);
    CHECK(seat.input_axis(1, 0x10000u).status().code() == StatusCode::not_found);
    // A device without ABS is not asked; the default refuses anyway.
    CHECK(seat.input_axis(0, OK_INPUT_ABS_X).status().code() == StatusCode::not_found);
    CHECK(static_cast<display::InputDevice&>(keyboard).axis(OK_INPUT_ABS_X).status().code() == StatusCode::not_found);
    tablet.kinds = 1u << OK_INPUT_TYPE_KEY;
    CHECK(seat.input_axis(1, OK_INPUT_ABS_X).status().code() == StatusCode::not_found);
    CHECK(seat.input_axis(2, OK_INPUT_ABS_X).status().code() == StatusCode::no_device);
}

// A scanout with two modes whose framebuffer moves on a switch.
class ModalScanout final : public display::ScanoutDevice
{
public:
    display::ScanoutMode mode() const override
    {
        return mode_at(active_);
    }

    u32* framebuffer() override
    {
        return active_ ? large_.data() : small_.data();
    }

    Status activate() override
    {
        return {};
    }

    Status flush(u32, u32, u32, u32) override
    {
        return {};
    }

    Status deactivate() override
    {
        return {};
    }

    usize mode_count() const override
    {
        return 2;
    }

    display::ScanoutMode mode_at(usize index) const override
    {
        return index ? display::ScanoutMode{32, 16, 128, 75000, false} : display::ScanoutMode{16, 8, 64, 0, false};
    }

    usize active_mode() const override
    {
        return active_;
    }

    Status set_mode(usize index) override
    {
        if (index > 1)
        {
            return Status::invalid_argument("mode");
        }
        active_ = index;
        ++switches;
        return {};
    }

    usize active_{0}, switches{0};
    std::vector<u32> small_ = std::vector<u32>(16 * 8), large_ = std::vector<u32>(32 * 16);
};

void modes()
{
    display::Seat seat;
    ModalScanout scanout;
    CHECK(seat.add_scanout(scanout, "modal0").value() == 0);
    auto info = seat.display_info(0);
    CHECK(info && info.value().mode_count == 2 && info.value().active_mode == 0);
    CHECK(
        info.value().modes[0].width == 16 && info.value().modes[1].width == 32
        && info.value().modes[1].refresh_mhz == 75000
    );
    CHECK(info.value().modes[0].refresh_mhz == display::default_refresh_mhz);
    CHECK(seat.set_mode(40, 0, 1, 0).code() == StatusCode::denied); // No lease.
    CHECK(seat.acquire(40, alive_set({40})));
    CHECK(seat.set_mode(40, 0, 2, 0).code() == StatusCode::invalid_argument);
    CHECK(seat.set_mode(40, 0, 0, 0) && scanout.switches == 0); // Already active.
    CHECK(seat.set_mode(40, 0, 1, 1'000'000'000) && scanout.switches == 1);
    CHECK(seat.display_info(0).value().active_mode == 1 && seat.period_ns(0) == 1'000'000'000'000ull / 75000);
    std::array<ok_display_event, 2> events{};
    auto read = seat.read_display_events(40, 0, 1'000'000'000, events);
    CHECK(read && read.value() == 1 && events[0].type == OK_DISPLAY_EVENT_MODE_CHANGED && events[0].data == 1);
    // A buffer of the new size is admitted; presenting copies into the moved framebuffer.
    auto reserved = seat.reserve_buffer(40, 0, 32, 16, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(reserved && seat.commit_buffer(*reserved.value(), allocate(reserved.value()->length).value()));
    put(*reserved.value(), 31, 15, 0x00abcdefu);
    CHECK(seat.present(40, 0, reserved.value()->handle, 0, 1'000'000'000, page_of));
    CHECK(scanout.large_[15 * 32 + 31] == 0x00abcdefu);

    // A change ends the flips before it, due or not, and is told even after
    // more of them than the queue holds.
    std::mt19937 random(15);
    u64 now = 2'000'000'000;
    const auto flip = [&]
    {
        now += random() % 20'000'000;
        return seat.present(40, 0, reserved.value()->handle, OK_DISPLAY_PRESENT_EVENT, now, page_of);
    };
    for (u32 round = 0; round < 200; ++round)
    {
        for (u32 left = random() % 40; left; --left)
        {
            if (!flip() || random() % 8 == 0)
            {
                static_cast<void>(seat.read_display_events(40, 0, now + 40'000'000, {events.data(), 1}));
            }
        }
        const u32 mode = seat.display_info(0).value().active_mode ^ 1;
        CHECK(seat.set_mode(40, 0, mode, now));
        const auto later = flip();
        CHECK(later);
        now = later.value().deadline_ns;
        read = seat.read_display_events(40, 0, now, events);
        CHECK(read && read.value() == 2 && events[0].type == OK_DISPLAY_EVENT_MODE_CHANGED && events[0].data == mode);
        CHECK(events[1].type == OK_DISPLAY_EVENT_VBLANK && events[1].sequence == later.value().sequence);
        CHECK(seat.read_display_events(40, 0, now, events).status().code() == StatusCode::would_block);
    }
    CHECK(seat.retire(40, release));
}

void device_nodes(FakeScanout& scanout, FakeInput& input)
{
    static fs::DeviceFileSystem devfs;
    auto& kernel_seat = display::seat();
    CHECK(!devfs.root().lookup("display0") && !devfs.root().lookup("seat0") && !devfs.root().lookup("input"));
    CHECK(devfs.root().list().value().count == fs::DeviceFileSystem::root_entry_count);
    CHECK(kernel_seat.add_scanout(scanout, "ramfb0").value() == 0);
    CHECK(kernel_seat.add_input(input, "ps2-keyboard0").value() == 0);
    auto listing = devfs.root().list();
    CHECK(listing && listing.value().count == fs::DeviceFileSystem::root_entry_count + 3);
    auto* display = devfs.root().lookup("display0");
    CHECK(display && display->display_node() == (fs::DisplayNode{fs::DisplayNodeKind::display, 0}));
    auto metadata = display->metadata();
    CHECK(metadata.type == fs::NodeType::device && metadata.attributes.special == (fs::FilesystemDevice{240, 0}));
    CHECK(fs::display_major == OK_DISPLAY_NODE_MAJOR && fs::display_major != fs::drm_major);
    CHECK(!devfs.root().lookup("display1"));
    auto* seat = devfs.root().lookup("seat0");
    CHECK(seat && seat->display_node().kind == fs::DisplayNodeKind::seat);
    CHECK(seat->metadata().attributes.special == (fs::FilesystemDevice{10, 242}));
    auto* inputs = devfs.root().lookup("input");
    CHECK(inputs && inputs->list().value().count == 1 && inputs->list().value().entries[0].name.view() == "event0");
    auto* event = inputs->lookup("event0");
    CHECK(event && event->display_node() == (fs::DisplayNode{fs::DisplayNodeKind::input, 0}));
    CHECK(event->metadata().attributes.special == (fs::FilesystemDevice{13, 64}));
    CHECK(!inputs->lookup("event1") && inputs->lookup("..") == &devfs.root());
    CHECK(display->read(0, 1).status().code() == StatusCode::unsupported);
    CHECK(devfs.root().metadata().link_count == 5); // ., .., pts, shm and input.
    // Every seat node is root's alone until root gives it away, node by node;
    // the new owner cannot pass it on, and the record is seat0's, so another
    // device filesystem shows the same.
    static fs::DeviceFileSystem other;
    constexpr user::Credentials root{}, holder{.uid = 71, .gid = 71, .euid = 71, .egid = 71};
    auto access = [](const fs::Metadata& m) { return std::array<u32, 3>{m.mode & 07777u, m.uid, m.gid}; };
    using Access = std::array<u32, 3>;
    for (auto* node : {display, seat, event})
    {
        CHECK(access(node->metadata()) == (Access{0600, 0, 0}));
        CHECK(node->change_owner(71, 71, holder).status().code() == StatusCode::permission);
        CHECK(node->change_mode(0666, holder).status().code() == StatusCode::permission);
        CHECK(node->change_owner(71, 71, root).ok());
        CHECK(access(node->metadata()) == (Access{0600, 71, 71}));
        CHECK(node->change_mode(0666, holder).status().code() == StatusCode::permission);
        CHECK(node->change_owner(1000, 1000, holder).status().code() == StatusCode::permission);
        CHECK(node->change_mode(04640, root).ok()); // Set-ID bits mean nothing here.
        CHECK(access(node->metadata()) == (Access{0640, 71, 71}));
        CHECK(node->change_owner(~u32{0}, 0, root).ok());
        CHECK(access(node->metadata()) == (Access{0640, 71, 0}));
        CHECK(node->chmod(0666).code() == StatusCode::permission && node->chown(0, 0).code() == StatusCode::permission);
        if (node == display)
        {
            CHECK(access(seat->metadata()) == (Access{0600, 0, 0}));
        }
    }
    CHECK(access(other.root().lookup("display0")->metadata()) == (Access{0640, 71, 0}));
    CHECK(access(inputs->list().value().entries[0].metadata) == (Access{0640, 71, 0}));
}
} // namespace

static bool rescue_post{};

extern "C" void ok_platform_ps2_handoff(bool lent, display::Ps2Framing& framing)
{
    CHECK(display::rescue_input_lent());
    rescue_post = !lent;
    framing.packet_size = 4;
}

int main()
{
    CHECK(constant_seat.scanout_count() == 0 && constant_seat.generation() == 0);
    rescue_dma();
    rescue_transfer();
    CHECK(!display::rescue_input_lent());
    display::Ps2Framing framing{};
    static_assert(!std::is_invocable_v<decltype(display::lend_rescue_input), bool>);
    display::lend_rescue_input(true, framing);
    CHECK(framing.packet_size == 4 && !rescue_post);
    CHECK(display::rescue_input_lent());
    for (usize size : {3u, 4u})
    {
        for (usize index = 1; index < size; ++index)
        {
            display::Ps2Framing tail{size};
            tail.leave(index, true);
            CHECK(tail.discard_key(0x48) && !tail.discard_key(0x1e));
            for (usize i = index; i < size; ++i)
            {
                tail.leave(0, false);
                CHECK(tail.discard_mouse());
            }
            CHECK(!tail.discard_mouse());
        }
    }
    CHECK(framing.discard_key(0xe1));
    framing.leave(0, false);
    for (usize i = 0; i < 5; ++i)
    {
        CHECK(framing.discard_key(0xe1));
    }
    CHECK(!framing.discard_key(0x1e));
    display::lend_rescue_input(false, framing);
    CHECK(rescue_post && !display::rescue_input_lent());
    display::Seat seat;
    FakeScanout scanout(100, 40, 448); // Pitch wider than the row: rows are placed by pitch.
    FakeInput input;
    devices_and_lease(seat, scanout, input);
    buffers(seat);
    vblank_limits();
    present_and_vblank(seat, scanout);
    input_queues(seat, input);
    readiness_and_revocation(seat, scanout, input);
    modes();
    successive_leases();
    successive_revocations();
    input_retirement();
    discard_backlog();
    merged_spans();
    declined_input();
    axes();
    FakeScanout second(64, 32, 256);
    FakeInput keyboard;
    device_nodes(second, keyboard);
    std::printf(
        "DISPLAY_SEAT_MODEL_PASS checks=%zu lease=1 buffers=1 present=1 vblank=1 input=1 retire=1 devfs=1 "
        "readiness=1 revoke=1 modes=1 axes=1 access=1 guest=0\n",
        checks
    );
    return 0;
}
