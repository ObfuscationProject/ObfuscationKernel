// Real module file table and node, fake device and user memory.
#include "../kernel/model/audio.hpp"
#include "hosted_race.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/uapi/audio.h"
#include "ok/uapi/syscall.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>

using namespace ok;
using namespace ok::audio;

namespace
{
u64 monotonic = 1, rtc_resolution = 1;
time::EpochTime rtc{};
unsigned rtc_reads{};
bool no_clock{}, no_rtc{};
Service* output;
auto& files = fs::kernel_module_files;
u16 index_of_node;
std::atomic<unsigned> wakes{};
std::atomic<bool> watching{}, woken{};
bool bad_read{}, bad_write{};
std::function<void()> during_store{}, during_load{}, during_wake{};
std::array<std::byte, period_bytes> pcm{};
const ModuleCall root{&root, 1, 1, 0, 0, 0, 0, 0, 0};
const ModuleCall mixer{&mixer, 10, 10, 42, 42, 42, 42, 0, 0};

void invoke(std::function<void()>& hook)
{
    if (hook)
    {
        std::exchange(hook, {})();
    }
}

struct File
{
    ModuleCall call;
    ModuleFile* file{};

    explicit File(ModuleCall identity = mixer, u32 mode = OK_O_WRONLY)
        : call(identity)
    {
        auto handle = files.open_node(index_of_node, mode, call);
        assert(handle);
        file = files.acquire(handle.value()).value();
        assert(files.put(handle.value()));
    }

    File(const File&) = delete;

    ~File()
    {
        close();
    }

    void close()
    {
        if (file)
        {
            assert(files.put(std::exchange(file, nullptr)));
        }
    }

    template <typename Record>
    i64 control(u32 command, Record& record)
    {
        return file->operations->ioctl(*file, call, command, reinterpret_cast<uptr>(&record));
    }

    i64 write(usize size = period_bytes)
    {
        u64 position{};
        return file->operations->write(*file, call, reinterpret_cast<uptr>(pcm.data()), size, position);
    }

    u32 poll() const
    {
        return file->operations->poll(*file, nullptr);
    }

    i64 session(u64 generation, u32 active)
    {
        ok_audio_session command{sizeof(command), 1, generation, active, 0};
        return control(OK_AUDIO_IOC_SESSION, command);
    }

    ok_audio_lease acquire(u64 session)
    {
        ok_audio_lease lease{sizeof(lease), 1, session, 0, {}};
        assert(!control(OK_AUDIO_IOC_ACQUIRE, lease) && lease.generation);
        return lease;
    }

    ok_audio_config config(ok_audio_lease lease)
    {
        return {sizeof(ok_audio_config), 1, lease.session, lease.generation, 1, 48000, 2, 960, 6, 0};
    }

    ok_audio_status status(ok_audio_lease lease)
    {
        ok_audio_status record{};
        record.size = sizeof(record);
        record.version = 1;
        record.session = lease.session;
        record.generation = lease.generation;
        assert(!control(OK_AUDIO_IOC_GET_STATUS, record));
        return record;
    }

    void prepare(ok_audio_lease lease)
    {
        auto request = config(lease);
        assert(!control(OK_AUDIO_IOC_CONFIGURE, request));
        assert(!control(OK_AUDIO_IOC_PREPARE, lease));
    }

    void start(ok_audio_lease lease)
    {
        for (unsigned i = 0; i < target; ++i)
        {
            assert(write() == period_bytes);
        }
        assert(!control(OK_AUDIO_IOC_START, lease));
        assert(status(lease).state == OK_AUDIO_RUNNING && !poll());
    }
};

struct Fixture
{
    model::Fake device;
    Service service;

    Fixture()
    {
        output = &service;
        assert(service.attach(device, "test0"));
    }

    ~Fixture()
    {
        assert(!files.statistics().files);
        output = nullptr;
    }
};

void storage()
{
    auto& heap = native_module_loader().module_memory();
    constexpr auto slot = memory::kernel_memory_slot;
    assert(!files.open_node(index_of_node, OK_O_WRONLY, mixer) && !files.statistics().files);
    constexpr usize pages = 32;
    alignas(65536) static std::byte ram[pages * 4096];
    static memory::FrameMetadataStorage<pages> metadata;
    static memory::FrameAllocator frames;
    static memory::SlabAllocator slab;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
    assert(frames.initialize({&region, 1}, 4096, metadata.bytes) && slab.initialize(frames, 16, 0));
    assert(heap.bind(frames, &slab, 0) && heap.clean(slot));
    Fixture f;
    {
        // The other kernel files are kept for the window services and root.
        std::array<sched::ModuleFileHandle, fs::ModuleFileTable::ordinary_window_files> handles;
        for (auto& handle : handles)
        {
            auto file = files.open_node(index_of_node, OK_O_WRONLY, mixer);
            assert(file);
            handle = file.value();
        }
        assert(!files.open_node(index_of_node, OK_O_WRONLY, mixer));
        assert(heap.usage(slot).heap_objects == handles.size());
        auto before = wakes.load();
        revoke();
        assert(wakes == before + handles.size());
        for (auto handle : handles)
        {
            assert(files.put(handle));
        }
    }
    assert(heap.clean(slot));
    File control(root, 0);
    assert(!control.session(2, 1));
    File a;
    auto lease = a.acquire(2);
    a.prepare(lease);
    const auto bytes = heap.usage(slot).heap_bytes;
    std::array<void*, pages> pressure{};
    for (auto& address : pressure)
    {
        auto page = heap.allocate(slot, period_bytes, memory::AllocationContext::kernel);
        if (!page)
        {
            break;
        }
        address = page.value();
    }
    assert(a.write() == -OK_ENOMEM && !f.device.depth);
    for (auto* address : pressure)
    {
        if (address)
        {
            assert(heap.free(slot, address, period_bytes));
        }
    }
    during_load = [&] { assert(heap.usage(slot).heap_bytes == bytes + 4096); };
    assert(a.write() == period_bytes && heap.usage(slot).heap_bytes == bytes);
    bad_read = true;
    assert(a.write() == -OK_EFAULT && heap.usage(slot).heap_bytes == bytes);
    bad_read = false;
}

void admission_fence()
{
    Fixture f;
    File control(root, OK_O_RDONLY);
    assert(!control.session(1, 0));
    during_load = [] { revoke(); };
    assert(control.session(2, 1) == -OK_EINVAL);
    assert(!f.service.admitted() && f.service.session() == 2);
    assert(control.session(4, 1) == -OK_EINVAL && !f.service.admitted());
    assert(!control.session(3, 1));
    revoke();
    revoke();
    assert(!f.service.admitted() && f.service.session() == 5);
    assert(control.session(5, 1) == -OK_EINVAL);
}

void contracts()
{
    Fixture f;
    auto& d = f.device;
    File control(root, OK_O_RDONLY);
    File early;
    ok_audio_info info{};
    info.size = sizeof(info);
    info.version = 1;
    assert(!early.control(OK_AUDIO_IOC_GET_INFO, info));
    assert(
        !info.active && info.rate == 48000 && info.format == 1 && info.period_frames == 960 && info.channels == 2
        && info.periods == 6 && info.target == 5 && info.refill == 3 && !std::strcmp(info.name, "test0")
    );
    ok_audio_lease lease{sizeof(lease), 1, 0, 0, {}};
    assert(early.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EACCES);
    assert(control.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EBADF);
    assert(early.session(1, 1) == -OK_EPERM && File(mixer, OK_O_RDONLY).session(1, 1) == -OK_EPERM);
    assert(control.session(1, 2) == -OK_EINVAL && !control.session(1, 1) && control.session(1, 0) == -OK_EINVAL);
    assert(early.poll() == module_poll_hup);
    File a, b;
    lease.session = 1;
    lease.reserved[1] = 1;
    assert(a.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EINVAL);
    lease.reserved[1] = 0;
    bad_write = true;
    assert(a.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EFAULT && !f.service.owner().file);
    bad_write = false;
    lease = a.acquire(1);
    assert(b.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EBUSY && b.write() == -OK_EACCES);
    bad_write = true;
    assert(a.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EFAULT);
    bad_write = false;
    assert(a.acquire(1).generation == lease.generation);
    assert(a.poll() == module_poll_in);
    auto request = a.config(lease);
    request.version = 2;
    assert(a.control(OK_AUDIO_IOC_CONFIGURE, request) == -OK_EINVAL);
    request.version = 1;
    request.size = ~0U;
    assert(a.control(OK_AUDIO_IOC_CONFIGURE, request) == -OK_EINVAL);
    request.size = sizeof(request);
    request.reserved = 1;
    assert(a.control(OK_AUDIO_IOC_CONFIGURE, request) == -OK_EINVAL);
    request.reserved = 0;
    request.periods = ~0U;
    assert(a.control(OK_AUDIO_IOC_CONFIGURE, request) == -OK_EINVAL);
    bad_read = true;
    request.periods = 6;
    assert(a.control(OK_AUDIO_IOC_CONFIGURE, request) == -OK_EFAULT);
    bad_read = false;
    assert(a.status(lease).state == OK_AUDIO_ACQUIRED && !a.poll());
    a.prepare(lease);
    assert(a.poll() == (module_poll_in | module_poll_out));
    auto status = a.status(lease);
    assert(a.poll() == module_poll_out && status.available_periods == 6);
    assert(a.write(0) == -OK_EINVAL && a.write(period_bytes - 1) == -OK_EINVAL && a.write(~usize{}) == -OK_EINVAL);
    bad_read = true;
    assert(a.write() == -OK_EFAULT && !d.depth);
    bad_read = false;
    // An inherited or passed file is still the same open, including its opener.
    a.call.pid = 11;
    assert(a.write() == -OK_EACCES && a.control(OK_AUDIO_IOC_DROP, lease) == -OK_EACCES);
    a.call = mixer;
    a.call.space = &b;
    assert(a.write() == -OK_EACCES && a.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_EACCES);
    a.call = mixer;
    pcm[0] = std::byte{0xff};
    pcm[1] = std::byte{0x7f};
    pcm[2] = std::byte{0};
    pcm[3] = std::byte{0x80};
    a.start(lease);
    assert(d.storage[0] == pcm);
    assert(a.write() == period_bytes && a.write() == -OK_EAGAIN);
    assert(!a.control(OK_AUDIO_IOC_DRAIN, lease));
    bad_write = true;
    assert(a.control(OK_AUDIO_IOC_GET_STATUS, status) == -OK_EFAULT && a.poll() == module_poll_in);
    bad_write = false;
    const auto draining = wakes.load();
    during_store = [&]
    {
        while (d.depth)
        {
            assert(d.consume());
        }
        poll_device();
    };
    assert(a.status(lease).state == OK_AUDIO_DRAINING && a.poll() == module_poll_in);
    assert(wakes == draining + 1);
    assert(poll_device() && wakes == draining + 1);
    status = a.status(lease);
    assert(!a.poll() && status.completed_frames == periods * period_frames && !status.error && !d.last_discard);
    assert(!a.control(OK_AUDIO_IOC_PREPARE, lease));
    a.start(lease);
    during_load = [&]
    {
        while (d.depth)
        {
            assert(d.consume());
        }
        assert(poll_device());
    };
    assert(a.write() == -OK_EPIPE);
    assert(a.poll() == (module_poll_err | module_poll_in) && a.write() == -OK_EPIPE);
    status = a.status(lease);
    assert(
        status.state == OK_AUDIO_XRUN && status.error == OK_EPIPE && status.missed_refills == 1 && !status.underruns
    );
    assert(a.poll() == module_poll_err);
    assert(!a.control(OK_AUDIO_IOC_PREPARE, lease));
    a.start(lease);
    during_load = [&]
    {
        assert(d.post({d.tokens[d.head], 0, Outcome::missed_refill}));
        assert(poll_device() && !a.control(OK_AUDIO_IOC_PREPARE, lease));
    };
    assert(a.write() == -OK_EINVAL);
    assert(a.status(lease).missed_refills == 2 && !d.depth);
    assert(!a.control(OK_AUDIO_IOC_RELEASE, lease));
    auto fresh = a.acquire(1);
    assert(fresh.generation != lease.generation && a.control(OK_AUDIO_IOC_RELEASE, lease) == -OK_EACCES);
    a.prepare(fresh);
    during_load = [&]
    {
        assert(!a.control(OK_AUDIO_IOC_DROP, fresh));
        assert(!a.control(OK_AUDIO_IOC_PREPARE, fresh));
    };
    assert(a.write() < 0 && !d.depth);
    a.start(fresh);
    during_load = [&] { assert(!control.session(2, 0)); };
    assert(a.write() < 0 && a.poll() == module_poll_hup && !d.depth && d.last_discard);
    assert(!control.session(3, 1) && a.control(OK_AUDIO_IOC_ACQUIRE, fresh) == -OK_ENXIO);
    File next;
    during_store = [] { revoke(); };
    lease.session = 3;
    assert(next.control(OK_AUDIO_IOC_ACQUIRE, lease) == -OK_ENXIO && !f.service.owner().file);
    assert(!control.session(5, 1));
    File active;
    fresh = active.acquire(5);
    active.prepare(fresh);
    active.start(fresh);
    assert(files.reference(active.file));
    auto* inherited = active.file;
    active.close();
    assert(d.running);
    retire_process(mixer.pid);
    assert(
        !d.running && !f.service.owner().file && inherited->operations->poll(*inherited, nullptr) == module_poll_hup
    );
    File restarted;
    fresh = restarted.acquire(5);
    assert(files.put(inherited) && f.service.owner().file == restarted.file);
    restarted.prepare(fresh);
    restarted.start(fresh);
    restarted.close();
    assert(!d.running && !d.depth);
}

void drain_deadline()
{
    enum Scenario
    {
        partial,
        frozen,
        coarse,
        unavailable,
        published,
        regressed,
        restarted,
        midway,
        both_frozen
    };

    for (auto path : {partial, frozen, coarse, unavailable, published, regressed, restarted, midway, both_frozen})
    {
        Fixture f;
        File control(root, OK_O_RDONLY);
        assert(!control.session(1, 1));
        File a;
        auto lease = a.acquire(1);
        a.prepare(lease);
        a.start(lease);
        auto& d = f.device;
        const auto left = path == partial ? 2U : target;
        while (d.depth > left)
        {
            assert(d.consume());
        }
        monotonic = path == regressed ? ~u64{} - 5 : 100;
        no_clock = path == coarse || path == unavailable;
        no_rtc = path == unavailable;
        rtc_resolution = path == coarse ? time::nanoseconds_per_second : 1;
        rtc = {70, 0};
        rtc_reads = 0;
        smp::return_work[0].begin();
        sched::idle_window.begin();
        {
            smp::ScopedHostedCpu remote(1);
            assert(!a.control(OK_AUDIO_IOC_DRAIN, lease));
        }
        assert(drain_pending() && smp::return_work[0].pending() && !sched::idle_window.valid());
        sched::idle_window.end();
        auto status = a.status(lease);
        assert(status.state == OK_AUDIO_DRAINING && status.queued_periods == left);
        const u32 budget = 250000000 + left * 20000000;
        if (path == partial || path == published || path == restarted)
        {
            monotonic += budget - 1;
            assert(d.consume() && poll_device() && f.service.state() == State::draining);
            assert(!rtc_reads && a.status(lease).queued_periods == left - 1);
            if (path == published)
            {
                while (d.depth)
                {
                    assert(d.consume());
                }
            }
            if (path == restarted)
            {
                assert(!a.control(OK_AUDIO_IOC_DROP, lease));
                a.prepare(lease);
                a.start(lease);
                assert(!a.control(OK_AUDIO_IOC_DRAIN, lease));
                ++monotonic;
                assert(poll_device() && a.status(lease).state == OK_AUDIO_DRAINING);
                monotonic += budget - 2;
            }
            assert(poll_device(false) && f.service.state() == State::draining);
            ++monotonic;
            assert(poll_device(path == restarted) && !drain_pending());
            if (path == published)
            {
                assert(a.status(lease).state == OK_AUDIO_CONFIGURED && !d.resets);
                continue;
            }
        }
        else
        {
            const u32 elapsed = path == midway ? 100000000 : 0;
            monotonic += elapsed;
            if (path == regressed)
            {
                monotonic = 1;
            }
            for (unsigned i = 0; i < 128; ++i)
            {
                assert(poll_device(path == regressed));
            }
            assert(rtc_reads && f.service.state() == State::draining);
            if (path == coarse)
            {
                ++rtc.seconds;
            }
            else if (path != both_frozen)
            {
                rtc.nanoseconds = budget - elapsed - 1;
            }
            for (unsigned i = 0; i < 128; ++i)
            {
                assert(poll_device(path == regressed));
            }
            assert(f.service.state() == State::draining);
            if (path != both_frozen)
            {
                rtc = time::add_elapsed(rtc, rtc_resolution).value();
            }
            const unsigned bound = no_rtc || path == both_frozen ? 1U << 21 : 128U;
            for (unsigned i = 0; f.service.present() && i < bound; ++i)
            {
                assert(poll_device(path == regressed));
            }
        }
        assert(!drain_pending());
        assert(f.service.state() == State::lost && d.resets == 1 && f.service.progress().uncertain);
        assert(a.poll() == (module_poll_hup | module_poll_err));
        assert(a.control(OK_AUDIO_IOC_GET_STATUS, status) == -OK_ENXIO);
    }
    no_clock = no_rtc = false;
    monotonic = 1;
}

void lease_timing()
{
    Fixture f;
    File control(root, OK_O_RDONLY);
    assert(!control.session(1, 1));
    File a, b;
    auto lease = a.acquire(1);
    a.prepare(lease);
    a.start(lease);
    assert(f.device.consume() && poll_device());
    f.device.timestamp = 123;
    f.device.latency = 42;
    assert(!a.control(OK_AUDIO_IOC_DROP, lease));
    assert(a.acquire(1).generation == lease.generation);
    auto final = a.status(lease);
    assert(final.timestamp_ns == 123 && final.latency_frames == 42);
    assert(!a.control(OK_AUDIO_IOC_RELEASE, lease));
    lease = b.acquire(1);
    auto fresh = b.status(lease);
    assert(!fresh.timestamp_ns && fresh.latency_frames == ~0U && !fresh.completed_frames);
    auto format = b.config(lease);
    assert(!b.control(OK_AUDIO_IOC_CONFIGURE, format));
    assert(!b.status(lease).timestamp_ns && b.status(lease).latency_frames == ~0U);
    assert(!b.control(OK_AUDIO_IOC_PREPARE, lease));
    f.device.timestamp = 456;
    f.device.latency = 11;
    assert(b.status(lease).timestamp_ns == 456 && b.status(lease).latency_frames == 11);
}

void stop_lower_bound()
{
    Fixture f;
    auto& d = f.device;
    d.uncertain_on_stop = true;
    File control(root, 0);
    assert(!control.session(1, 1));
    File a;
    auto lease = a.acquire(1);
    a.prepare(lease);
    assert(a.write() == period_bytes && !a.control(OK_AUDIO_IOC_DROP, lease));
    auto status = a.status(lease);
    assert(!status.flags && status.discarded_frames == period_frames);
    assert(!a.control(OK_AUDIO_IOC_PREPARE, lease));
    a.start(lease);
    assert(d.consume() && poll_device() && d.consume());
    d.consume_on_stop = true;
    assert(!a.control(OK_AUDIO_IOC_DROP, lease));
    status = a.status(lease);
    assert(status.flags == OK_AUDIO_POSITION_UNCERTAIN && !status.queued_periods);
    assert(status.completed_frames == 3 * period_frames && status.discarded_frames == period_frames);
    assert(status.submitted_frames == (target + 1) * period_frames && !status.error);
    assert(!a.control(OK_AUDIO_IOC_DROP, lease) && !a.control(OK_AUDIO_IOC_GET_STATUS, status));
    assert(status.flags == OK_AUDIO_POSITION_UNCERTAIN);
    assert(!a.control(OK_AUDIO_IOC_PREPARE, lease) && !a.control(OK_AUDIO_IOC_GET_STATUS, status));
    assert(!status.flags && !status.submitted_frames && !status.completed_frames && !status.discarded_frames);
    d.consume_on_stop = false;
    a.start(lease);
    assert(d.post({d.tokens[d.head], 0, Outcome::missed_refill}) && poll_device());
    status = a.status(lease);
    assert(status.flags && status.missed_refills == 1 && !status.underruns && !status.discarded_frames);
    assert(!a.control(OK_AUDIO_IOC_PREPARE, lease));
    status = a.status(lease);
    assert(!status.flags && status.missed_refills == 1 && !status.underruns && !status.submitted_frames);
}

void race()
{
    Fixture f;
    File control(root, 0);
    assert(!control.session(1, 1));
    File a;
    auto lease = a.acquire(1);
    a.prepare(lease);
    a.start(lease);
    for (unsigned i = 0; i < 120; ++i)
    {
        auto& d = f.device;
        assert(d.consume());
        const auto start = wakes.load();
        poll_device();
        assert(!a.poll() && wakes == start && !refill_tid.load());
        assert(d.consume());
        watching = false;
        woken = false;
        bool seen = false;
        test::race(
            2,
            [&](unsigned cpu)
            {
                if (cpu == 1)
                {
                    watching = true;
                    seen = a.poll() & module_poll_out;
                }
                else
                {
                    poll_device();
                }
            }
        );
        assert((seen || woken) && wakes == start + 1 && a.poll() == module_poll_out);
        assert(refill_tid.load() == mixer.tid);
        if (i == 0)
        {
            refill_tid.store(0);
            assert(poll_device() && !refill_tid.load());
        }
        assert(a.write() == period_bytes && a.write() == period_bytes);
        assert(!refill_tid.load());
    }
    // A device post racing a gate holder needs another pass without a new IRQ.
    assert(f.device.consume());
    smp::detail::hosted_gate_leaving = [](smp::LockRank rank)
    {
        if (rank == smp::LockRank::audio)
        {
            assert(!poll_device());
        }
    };
    assert(a.status(lease).queued_periods == target);
    smp::detail::hosted_gate_leaving = nullptr;
    assert(poll_device() && a.status(lease).queued_periods == target - 1);
    assert(f.device.consume() && poll_device() && refill_tid.load() == mixer.tid);
    // The pinned wake survives a simultaneous last descriptor close.
    during_wake = [&] { a.close(); };
    revoke();
    assert(!a.file && !f.device.depth && !f.service.owner().file && !refill_tid.load());
    assert(!test::lock_violations());
}

void random_model()
{
    std::mt19937 random(0x71aa41);
    unsigned lost{}, downs{}, exits{}, closes{}, revokes{}, drains{}, underruns{};
    for (unsigned i = 0; i < 100; ++i)
    {
        Fixture f;
        auto& d = f.device;
        File control(root, 0);
        u64 session = 1;
        assert(!control.session(session, 1));
        for (unsigned n = 0; n < 60; ++n)
        {
            File a;
            auto lease = a.acquire(session);
            a.prepare(lease);
            a.start(lease);
            u32 depth = target;
            for (unsigned k = 0; k < random() % 15; ++k)
            {
                if (random() % 2 && depth < periods)
                {
                    assert(a.write() == period_bytes);
                    ++depth;
                }
                else if (depth > 1)
                {
                    assert(d.consume());
                    poll_device();
                    --depth;
                }
                assert(a.poll() == (depth <= refill ? module_poll_out : 0U));
                assert(a.status(lease).queued_periods == depth);
            }
            const auto event = random() % (n > 35 ? 7 : 5);
            if (event == 0)
            {
                assert(!a.control(OK_AUDIO_IOC_DRAIN, lease));
                while (d.depth)
                {
                    assert(d.consume());
                }
                poll_device();
                assert(a.status(lease).state == OK_AUDIO_CONFIGURED);
                ++drains;
            }
            else if (event == 1)
            {
                while (d.depth)
                {
                    assert(d.consume());
                }
                poll_device();
                assert(a.status(lease).missed_refills == 1);
                ++underruns;
            }
            else if (event == 2)
            {
                assert(!control.session(++session, 1));
                assert(a.poll() == module_poll_hup);
                ++revokes;
            }
            else if (event == 3)
            {
                retire_process(mixer.pid);
                assert(a.poll() == module_poll_hup && a.write() < 0);
                ++exits;
            }
            else if (event == 4)
            {
                a.close();
                ++closes;
            }
            else if (event == 5)
            {
                d.lost = true;
                poll_device();
                assert(a.poll() == (module_poll_hup | module_poll_err) && !d.depth && d.resets == 1);
                ++lost;
                break;
            }
            else
            {
                assert(shutdown() && a.poll() == module_poll_hup && !d.depth && d.resets == 1);
                ++downs;
                break;
            }
            assert(!d.depth && !d.running);
        }
    }
    assert(lost && downs && exits && closes && revokes && drains && underruns);
}
} // namespace

namespace ok
{
Result<u64> arch::monotonic_nanoseconds()
{
    if (no_clock)
    {
        return Status::io_error();
    }
    return monotonic;
}

Result<time::EpochReading> arch::read_epoch_source()
{
    assert(smp::current_cpu() == 0);
    ++rtc_reads;
    if (no_rtc)
    {
        return Status::io_error();
    }
    return time::EpochReading{rtc, time::EpochSource::goldfish, rtc_resolution};
}

NativeModuleLoader& native_module_loader()
{
    static NativeModuleLoader loader;
    return loader;
}

audio::Service& audio::playback()
{
    return *output;
}

void smp::detail::rcu_checkpoint(const char*)
{
}

Status native_module_copy_from_user(const ModuleCall&, void* to, uptr from, usize size)
{
    if (bad_read)
    {
        return Status::fault();
    }
    std::memcpy(to, reinterpret_cast<const void*>(from), size);
    invoke(during_load);
    return {};
}

Status native_module_copy_to_user(const ModuleCall&, uptr to, const void* from, usize size)
{
    if (bad_write)
    {
        return Status::fault();
    }
    std::memcpy(reinterpret_cast<void*>(to), from, size);
    invoke(during_store);
    return {};
}

void native_module_file_wake(ModuleFile* file)
{
    assert(files.handle_of(file));
    ++wakes;
    if (watching)
    {
        woken = true;
    }
    invoke(during_wake);
    assert(files.handle_of(file));
}
} // namespace ok

int main()
{
    Service empty;
    output = &empty;
    assert(start_service() && !files.find_node(-1, "audio0"));
    model::Fake device;
    assert(empty.attach(device, "fake") && start_service());
    index_of_node = *files.find_node(-1, "audio0");
    assert(files.node(index_of_node).mode == 0600);
    storage();
    admission_fence();
    contracts();
    drain_deadline();
    lease_timing();
    stop_lower_bound();
    race();
    random_model();
    assert(!test::lock_violations());
    assert(native_module_loader().module_memory().clean(memory::kernel_memory_slot));
    std::puts("PASS audio node, copy faults, poll race, revocation and random file lifecycle");
}
