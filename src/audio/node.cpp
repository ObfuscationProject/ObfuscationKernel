#include "ok/audio/node.hpp"

#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/audio/service.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/uapi/audio.h"
#include "ok/uapi/syscall.h"

#include <new>
#include <type_traits>

namespace ok::audio
{
namespace
{
static_assert(sizeof(ok_audio_info) == 104 && sizeof(ok_audio_session) == 24 && sizeof(ok_audio_lease) == 32);
static_assert(sizeof(ok_audio_config) == 48 && sizeof(ok_audio_status) == 104);
static_assert(
    playback_format
    == Format{OK_AUDIO_S16LE, OK_AUDIO_RATE, OK_AUDIO_CHANNELS, OK_AUDIO_PERIOD_FRAMES, OK_AUDIO_PERIODS}
);
static_assert(period_bytes == OK_AUDIO_PERIOD_BYTES && target == OK_AUDIO_TARGET && refill == OK_AUDIO_REFILL);
static_assert(
    static_cast<u32>(State::acquired) == OK_AUDIO_ACQUIRED && static_cast<u32>(State::configured) == OK_AUDIO_CONFIGURED
    && static_cast<u32>(State::prepared) == OK_AUDIO_PREPARED && static_cast<u32>(State::running) == OK_AUDIO_RUNNING
    && static_cast<u32>(State::draining) == OK_AUDIO_DRAINING && static_cast<u32>(State::xrun) == OK_AUDIO_XRUN
);

using Gate = smp::ServingGate<smp::LockRank::audio>;
constexpr Gate& gate = service_gate;

// The gate protects both clock samples. Only CPU 0 reads the board RTC.
struct DrainDeadline
{
    u64 remaining{}, last{};
    time::EpochTime limit{};
    u32 stalled{};
    bool started{}, fallback{};

    void arm(u32 queued)
    {
        *this = {};
        constexpr u64 period_ns = period_frames * time::nanoseconds_per_second / playback_format.rate;
        constexpr u64 allowance = 250000000;
        remaining = queued * period_ns + allowance;
        if (auto now = arch::monotonic_nanoseconds())
        {
            started = true;
            last = now.value();
        }
    }

    bool expired()
    {
        if (auto now = arch::monotonic_nanoseconds(); started && now && now.value() > last)
        {
            const auto elapsed = now.value() - last;
            if (elapsed >= remaining)
            {
                return true;
            }
            remaining -= elapsed;
            last = now.value();
            if (!fallback)
            {
                stalled = 0;
                return false;
            }
        }
        // Bound even two failed clocks. Space out slow CMOS and I2C reads.
        if (++stalled == (1U << 20))
        {
            return true;
        }
        if (stalled % 32)
        {
            return false;
        }
        const auto rtc = arch::read_epoch_source();
        if (!rtc)
        {
            return false;
        }
        const auto sample = rtc.value().time;
        if (!fallback)
        {
            // A coarse first sample can precede the actual start by almost one tick.
            auto end = time::add_elapsed(sample, remaining + rtc.value().resolution_ns - 1);
            if (end)
            {
                limit = end.value();
                fallback = true;
            }
            return false;
        }
        return sample.seconds > limit.seconds
               || (sample.seconds == limit.seconds && sample.nanoseconds >= limit.nanoseconds);
    }
};

constinit DrainDeadline deadline{};
constinit std::atomic<bool> draining{};

memory::ModuleMemory& heap()
{
    return native_module_loader().module_memory();
}

// Only the current lease holder receives status edges.
constinit u64 acknowledged{}, notified{};

struct Open
{
    ModuleFile* file{};
    Open* next{};
    Open* wake_next{};
    const void* space{};
    u32 pid{}, euid{};
    u64 session{};
    bool retired{};
    std::atomic<u32> ready{}, waking{};

    [[nodiscard]] bool caller(const ModuleCall& call) const
    {
        return pid == call.pid && space == call.space && euid == call.euid;
    }

    [[nodiscard]] bool writable() const
    {
        return file->flags & (OK_O_WRONLY | OK_O_RDWR);
    }

    [[nodiscard]] bool hung_up() const
    {
        return retired || !playback().present() || (writable() && session != playback().session());
    }

    [[nodiscard]] u32 mask() const
    {
        const auto& s = playback();
        if (hung_up())
        {
            return module_poll_hup | (s.state() == State::lost ? module_poll_err : 0U);
        }
        if (s.owner().file != file)
        {
            return 0;
        }
        return (s.changes() != acknowledged ? module_poll_in : 0U) | (s.writable() ? module_poll_out : 0U)
               | (s.state() == State::xrun ? module_poll_err : 0U);
    }
};

static_assert(sizeof(Open) <= 64);
constinit Open* opens{};
// Start requires fresh writes by the current owner.
constinit u32 writer_tid{};

Open& opened(ModuleFile& file)
{
    return *static_cast<Open*>(file.private_data);
}

// Poll never waits for driver control. Publish before waking, with a file
// reference spanning the unlocked wake even if the last descriptor closes.
void publish_and_leave()
{
    const bool active = playback().state() == State::draining;
    if (active != draining.load(std::memory_order_relaxed))
    {
        if (active)
        {
            deadline.arm(playback().queued());
        }
        draining.store(active, std::memory_order_release);
        if (active)
        {
            smp::return_work[0].post_before_wake();
            if (sched::idle_window.earlier(smp::current_cpu() != 0))
            {
                smp::send_ipi(0, smp::ipi_kick);
            }
        }
    }
    Open* wakes{};
    const bool pending = playback().state() == State::running && playback().writable();
    if (!pending && refill_tid.load(std::memory_order_relaxed))
    {
        refill_tid.store(0, std::memory_order_relaxed);
    }
    for (auto* entry = opens; entry; entry = entry->next)
    {
        const auto mask = entry->mask();
        const auto old = entry->ready.load(std::memory_order_relaxed);
        // EPOLLET uses the wake sequence even if POLLIN stays set across a status copy.
        const bool changed = (mask & module_poll_in) && notified != playback().changes();
        if (mask != old || changed)
        {
            if (pending && ((mask & ~old) & module_poll_out))
            {
                refill_tid.store(writer_tid, std::memory_order_relaxed);
            }
            entry->ready.store(mask, std::memory_order_release);
            if (changed)
            {
                notified = playback().changes();
            }
            if (((mask & ~old) || changed) && !entry->waking.exchange(1, std::memory_order_acq_rel)
                && fs::kernel_module_files.reference(entry->file))
            {
                entry->wake_next = wakes;
                wakes = entry;
            }
        }
    }
    gate.leave();
    while (wakes)
    {
        auto* entry = wakes;
        wakes = entry->wake_next;
        auto* file = entry->file;
        // Pick up coalesced changes. A later edge takes a fresh pin.
        entry->waking.exchange(0, std::memory_order_acq_rel);
        native_module_file_wake(file);
        static_cast<void>(fs::kernel_module_files.put(file));
    }
}

template <typename Operation>
Status run(Operation operation)
{
    if (auto status = gate.enter(); !status)
    {
        return status;
    }
    const auto status = operation();
    publish_and_leave();
    return status;
}

i64 result(Status status)
{
    return status ? 0 : -syscall::ErrnoMapper::errno_for(status);
}

template <typename Record>
Status load(const ModuleCall& call, uptr argument, Record& record)
{
    if (auto status = native_module_copy_from_user(call, &record, argument, sizeof(record)); !status)
    {
        return status;
    }
    if (record.size != sizeof(record) || record.version != OK_AUDIO_UAPI_VERSION)
    {
        return Status::invalid_argument();
    }
    if constexpr (std::is_same_v<Record, ok_audio_status>)
    {
        if (record.flags & ~OK_AUDIO_POSITION_UNCERTAIN)
        {
            return Status::invalid_argument();
        }
    }
    else if constexpr (std::is_array_v<decltype(record.reserved)>)
    {
        if (record.reserved[0] || record.reserved[1])
        {
            return Status::invalid_argument();
        }
    }
    else if (record.reserved)
    {
        return Status::invalid_argument();
    }
    return {};
}

Status info(Open& open, const ModuleCall& call, uptr address)
{
    ok_audio_info record{};
    if (auto status = load(call, address, record); !status)
    {
        return status;
    }
    {
        Gate::Guard guard(gate);
        if (!guard.status())
        {
            return guard.status();
        }
        if (open.hung_up())
        {
            return Status::no_device();
        }
        record.session = playback().session();
        record.active = playback().admitted();
        record.format = s16le;
        record.rate = playback_format.rate;
        record.channels = playback_format.channels;
        record.period_frames = period_frames;
        record.periods = periods;
        record.target = target;
        record.refill = refill;
        const auto name = playback().name();
        for (usize i = 0; i < sizeof(record.name); ++i)
        {
            record.name[i] = i < name.size() ? name[i] : 0;
        }
    }
    return native_module_copy_to_user(call, address, &record, sizeof(record));
}

Status acquire(Open& open, const ModuleCall& call, uptr address, ok_audio_lease& lease)
{
    auto& s = playback();
    Owner candidate{};
    {
        Gate::Guard guard(gate);
        if (!guard.status())
        {
            return guard.status();
        }
        if (open.hung_up())
        {
            return Status::no_device();
        }
        auto offered = s.offer(open.file, open.pid, lease.session);
        if (!offered)
        {
            return offered.status();
        }
        candidate = offered.value();
    }
    lease.generation = candidate.generation;
    if (auto status = native_module_copy_to_user(call, address, &lease, sizeof(lease)); !status)
    {
        return status;
    }
    return run(
        [&]
        {
            const auto before = s.changes();
            auto status = open.hung_up() ? Status::no_device() : s.acquire(candidate, lease.session);
            if (status && s.changes() != before)
            {
                acknowledged = notified = before;
            }
            return status;
        }
    );
}

Status snapshot(Open& open, const ModuleCall& call, uptr address)
{
    auto& s = playback();
    ok_audio_status record{};
    if (auto status = load(call, address, record); !status)
    {
        return status;
    }
    u64 changes{};
    {
        Gate::Guard guard(gate);
        if (!guard.status())
        {
            return guard.status();
        }
        if (open.hung_up())
        {
            return Status::no_device();
        }
        if (record.session != open.session || !s.check({open.file, open.pid, record.generation}))
        {
            return Status::denied();
        }
        const auto progress = s.progress();
        const auto position = s.position();
        changes = s.changes();
        record.epoch = s.epoch();
        record.flags = progress.uncertain ? OK_AUDIO_POSITION_UNCERTAIN : 0;
        record.submitted_frames = progress.submitted;
        record.completed_frames = progress.completed;
        record.discarded_frames = progress.discarded;
        record.underruns = progress.underruns;
        record.missed_refills = progress.missed_refills;
        record.timestamp_ns = position.timestamp_ns;
        record.state = static_cast<u32>(s.state());
        record.queued_periods = s.queued();
        record.available_periods =
            position.available < periods - s.queued() ? position.available : periods - s.queued();
        record.latency_frames = position.latency_frames;
        record.error = s.state() == State::xrun ? OK_EPIPE : 0;
    }
    if (auto status = native_module_copy_to_user(call, address, &record, sizeof(record)); !status)
    {
        return status;
    }
    return run(
        [&]
        {
            if (changes == s.changes())
            {
                acknowledged = changes;
            }
            return Status::success();
        }
    );
}

Status control(Open& open, const ModuleCall& call, u32 command, uptr address)
{
    auto& s = playback();
    if (!open.caller(call))
    {
        return Status::denied();
    }
    if (command == OK_AUDIO_IOC_GET_INFO)
    {
        return info(open, call, address);
    }
    if (command == OK_AUDIO_IOC_SESSION)
    {
        if (call.euid || open.writable())
        {
            return Status::permission();
        }
        ok_audio_session session{};
        if (auto status = load(call, address, session); !status)
        {
            return status;
        }
        if (session.active > 1)
        {
            return Status::invalid_argument();
        }
        return run(
            [&]
            { return open.hung_up() ? Status::no_device() : s.change_session(session.generation, session.active != 0); }
        );
    }
    if (command < OK_AUDIO_IOC_ACQUIRE || command > OK_AUDIO_IOC_RELEASE)
    {
        return Status::not_terminal();
    }
    if (!open.writable())
    {
        return Status::bad_descriptor();
    }
    if (command == OK_AUDIO_IOC_GET_STATUS)
    {
        return snapshot(open, call, address);
    }
    if (command == OK_AUDIO_IOC_CONFIGURE)
    {
        ok_audio_config config{};
        if (auto status = load(call, address, config); !status)
        {
            return status;
        }
        return run(
            [&]
            {
                if (open.hung_up())
                {
                    return Status::no_device();
                }
                if (config.session != open.session)
                {
                    return Status::denied();
                }
                return s.configure(
                    {open.file, open.pid, config.generation},
                    {config.format, config.rate, config.channels, config.period_frames, config.periods}
                );
            }
        );
    }
    ok_audio_lease lease{};
    if (auto status = load(call, address, lease); !status)
    {
        return status;
    }
    if (command == OK_AUDIO_IOC_ACQUIRE)
    {
        return acquire(open, call, address, lease);
    }
    return run(
        [&]
        {
            if (open.hung_up())
            {
                return Status::no_device();
            }
            if (lease.session != open.session)
            {
                return Status::denied();
            }
            const Owner owner{open.file, open.pid, lease.generation};
            switch (command)
            {
                case OK_AUDIO_IOC_PREPARE:
                    return s.prepare(owner);
                case OK_AUDIO_IOC_START:
                    return s.start(owner);
                case OK_AUDIO_IOC_DRAIN:
                    return s.drain(owner);
                case OK_AUDIO_IOC_DROP:
                    return s.drop(owner);
                case OK_AUDIO_IOC_RELEASE:
                    return s.release(owner);
                default:
                    return Status::not_terminal();
            }
        }
    );
}

class Node final : public ModuleFileOperations
{
public:
    Status open(ModuleFile& file, const ModuleCall& call) override
    {
        if (!call.pid || !call.space)
        {
            return Status::denied();
        }
        Gate::Guard guard(gate);
        if (!guard.status())
        {
            return guard.status();
        }
        if (!playback().present())
        {
            return Status::no_device();
        }
        auto storage = heap().allocate(memory::kernel_memory_slot, sizeof(Open), memory::AllocationContext::kernel);
        if (!storage)
        {
            return Status::no_memory("playback open");
        }
        auto* entry = new (storage.value()) Open{};
        entry->file = &file;
        entry->space = call.space;
        entry->pid = call.pid;
        entry->euid = call.euid;
        entry->session = playback().session();
        entry->next = opens;
        opens = entry;
        file.private_data = entry;
        return {};
    }

    void release(ModuleFile& file) override
    {
        auto& entry = opened(file);
        static_cast<void>(run(
            [&]
            {
                auto** link = &opens;
                while (*link != &entry)
                {
                    link = &(*link)->next;
                }
                *link = entry.next;
                file.private_data = nullptr;
                auto& s = playback();
                return s.owner().file == &file ? s.release(s.owner()) : Status::success();
            }
        ));
        if (!file.private_data)
        {
            entry.~Open();
            static_cast<void>(heap().free(memory::kernel_memory_slot, &entry, sizeof(Open)));
        }
    }

    i64 ioctl(ModuleFile& file, const ModuleCall& call, u32 command, uptr argument) override
    {
        return result(control(opened(file), call, command, argument));
    }

    i64 write(ModuleFile& file, const ModuleCall& call, uptr address, usize count, u64&) override
    {
        if (count != period_bytes)
        {
            return -OK_EINVAL;
        }
        auto& open = opened(file);
        if (!open.caller(call) || !open.writable())
        {
            return -OK_EACCES;
        }
        auto& s = playback();
        Owner owner{};
        u64 epoch{};
        {
            Gate::Guard guard(gate);
            if (!guard.status())
            {
                return result(guard.status());
            }
            if (open.hung_up())
            {
                return -OK_ENXIO;
            }
            owner = s.owner();
            if (owner.file != &file)
            {
                return -OK_EACCES;
            }
            epoch = s.epoch();
        }
        // Copies may overlap, including across lease replacement.
        auto pcm = heap().allocate(memory::kernel_memory_slot, period_bytes, memory::AllocationContext::kernel);
        if (!pcm)
        {
            return -OK_ENOMEM;
        }
        auto status = native_module_copy_from_user(call, pcm.value(), address, count);
        if (status)
        {
            status = run(
                [&]
                {
                    auto submitted = s.write(owner, epoch, {static_cast<const std::byte*>(pcm.value()), period_bytes});
                    if (submitted)
                    {
                        writer_tid = call.tid;
                    }
                    return submitted;
                }
            );
        }
        static_cast<void>(heap().free(memory::kernel_memory_slot, pcm.value(), period_bytes));
        return status ? static_cast<i64>(count) : result(status);
    }

    u32 poll(ModuleFile& file, const ModuleCall* call) override
    {
        const auto& open = opened(file);
        if (call && !open.caller(*call))
        {
            return module_poll_hup;
        }
        return open.ready.load(std::memory_order_acquire);
    }
};

constinit Node node{};

void last_close(const void* space, sched::ModuleFileHandle handle)
{
    auto& files = fs::kernel_module_files;
    auto pin = files.acquire(handle);
    if (!pin)
    {
        return;
    }
    auto* file = pin.value();
    if (file->operations == &node && opened(*file).space == space)
    {
        static_cast<void>(run(
            [&]
            {
                opened(*file).retired = true;
                auto& s = playback();
                return s.owner().file == file ? s.release(s.owner()) : Status::success();
            }
        ));
    }
    static_cast<void>(files.put(file));
}
} // namespace

Status attach_playback(PlaybackDevice& device, std::string_view name)
{
    if (auto status = playback().attach(device, name); !status)
    {
        return status;
    }
    lifecycle = {retire_process, revoke, shutdown, last_close};
    return {};
}

Status start_service()
{
    if (!playback().present())
    {
        return {};
    }
    auto& files = fs::kernel_module_files;
    auto region =
        files.register_region(fs::kernel_file_slot, fs::audio_major, fs::audio_minor, 1, "audio", node, nullptr);
    if (!region)
    {
        return region.status();
    }
    auto status = files.add_node(fs::kernel_file_slot, region.value(), fs::audio_minor, "audio0", 0600);
    if (!status)
    {
        static_cast<void>(files.unregister_region(fs::kernel_file_slot, region.value()));
    }
    return status;
}

bool drain_pending()
{
    return draining.load(std::memory_order_acquire);
}

bool poll_device(bool notified)
{
    if (!gate.try_enter())
    {
        return !notified;
    }
    const bool expired = playback().state() == State::draining && deadline.expired();
    if (notified || expired)
    {
        static_cast<void>(playback().service(expired));
        publish_and_leave();
    }
    else
    {
        gate.leave();
    }
    return true;
}

void retire_process(u32 pid)
{
    static_cast<void>(run(
        [&]
        {
            for (auto* entry = opens; entry; entry = entry->next)
            {
                if (entry->pid == pid)
                {
                    entry->retired = true;
                }
            }
            auto& s = playback();
            return s.owner().pid == pid ? s.release(s.owner()) : Status::success();
        }
    ));
}

void revoke()
{
    static_cast<void>(run(
        []
        {
            auto& s = playback();
            // Invalidate an activation already in flight even while admission is closed.
            return s.session() == ~u64{} ? Status::success() : s.change_session(s.session() + 1, false);
        }
    ));
}

Status shutdown()
{
    return run([] { return playback().shutdown(); });
}
} // namespace ok::audio
