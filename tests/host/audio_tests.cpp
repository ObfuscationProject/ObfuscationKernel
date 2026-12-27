#include "../kernel/model/audio.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"

#include <cassert>
#include <cstdio>
#include <random>

using namespace ok;
using namespace ok::audio;
using model::Fake;

namespace
{
Fake published;
unsigned references{};
} // namespace

namespace ok::arch
{
Result<u64> monotonic_nanoseconds()
{
    return 1;
}

Result<time::EpochReading> read_epoch_source()
{
    return Status::not_initialized();
}

} // namespace ok::arch

namespace ok
{
Status native_module_copy_from_user(const ModuleCall&, void*, uptr, usize)
{
    return Status::fault();
}

Status native_module_copy_to_user(const ModuleCall&, uptr, const void*, usize)
{
    return Status::fault();
}

void native_module_file_wake(ModuleFile*)
{
    assert(false);
}

NativeModuleLoader& native_module_loader()
{
    static NativeModuleLoader loader;
    return loader;
}

Result<ModuleDeviceRef> NativeModuleLoader::acquire_device(
    ModuleDeviceClass kind,
    std::string_view name,
    std::string_view interface
)
{
    assert(kind == ModuleDeviceClass::audio && interface == "ok.audio.playback.v1");
    if (name != "virtio-snd0")
    {
        return Status::not_found();
    }
    ++references;
    return ModuleDeviceRef{1, 1, &published};
}

Status NativeModuleLoader::release_device(ModuleDeviceRef& ref)
{
    assert(ref.object == &published && references);
    --references;
    return {};
}
} // namespace ok

namespace
{
std::array<std::byte, period_bytes> pcm{std::byte{0xff}, std::byte{0x7f}, std::byte{0}, std::byte{0x80}};

struct Fixture
{
    Fake device;
    Service s;
    Owner owner{this, 7, 1};

    Fixture()
    {
        assert(!s.offer(this, 7, 0));
        assert(s.attach(device, "fake"));
        assert(!s.offer(this, 7, 0));
        assert(s.change_session(1, true));
        assert(s.offer(this, 7, 1).value() == owner);
        assert(s.acquire(owner, 1));
    }

    Status write()
    {
        return s.write(owner, s.epoch(), pcm);
    }

    void prepare()
    {
        assert(s.configure(owner, playback_format));
        assert(s.prepare(owner));
    }

    void run()
    {
        prepare();
        for (unsigned i = 0; i < target; ++i)
        {
            assert(!s.start(owner));
            assert(write());
        }
        assert(s.start(owner));
    }
};

void transitions()
{
    Fixture f;
    auto& s = f.s;
    auto& d = f.device;
    auto o = f.owner;
    assert(!s.prepare(o) && !s.start(o) && !s.drain(o) && !s.drop(o) && !f.write());
    assert(!s.offer(&s, 7, 1) && !s.offer(o.file, 8, 1));
    for (auto member : {&Format::channels, &Format::rate, &Format::encoding, &Format::depth, &Format::frames})
    {
        for (u32 n : {0U, 0x40000000U, ~0U})
        {
            auto bad = playback_format;
            bad.*member = n;
            assert(!s.configure(o, bad) && s.state() == State::acquired);
        }
    }
    f.prepare();
    assert(!s.configure(o, playback_format) && !s.prepare(o) && !s.drain(o));
    assert(!s.write(o, s.epoch(), std::span(pcm).first(0)));
    assert(!s.write(o, s.epoch(), std::span(pcm).first(period_bytes - 1)));
    d.blocked = true;
    assert(f.write().code() == StatusCode::would_block && !s.writable() && !s.queued());
    d.blocked = false;
    assert(s.service() && s.writable());
    for (unsigned i = 0; i < periods; ++i)
    {
        assert(f.write());
    }
    assert(!s.writable() && f.write().code() == StatusCode::would_block);
    auto first = d.tokens[0];
    assert(d.storage[0] == pcm && d.storage[5] == pcm);
    assert(s.start(o) && !s.start(o) && !s.configure(o, playback_format) && !s.prepare(o));
    assert(d.consume() && d.post({first, period_frames, Outcome::consumed}) && s.service());
    assert(s.queued() == 5 && s.progress().completed == period_frames && !s.writable());
    assert(d.consume() && d.consume() && s.service() && s.writable());
    assert(f.write() && !s.writable());
    assert(s.drain(o) && !s.drain(o) && !f.write());
    while (d.depth)
    {
        assert(d.consume());
    }
    assert(s.service() && s.state() == State::configured && !d.last_discard && !s.progress().missed_refills);
    assert(s.prepare(o) && f.write() && s.drop(o) && d.last_discard);
    assert(s.progress().discarded == period_frames && !d.depth && s.prepare(o));
    assert(!s.write(o, first.epoch, pcm) && f.write());
    assert(d.post({first, 0, Outcome::lost}) && s.service() && s.queued() == 1);
    assert(s.release(o) && !s.release(o) && !f.write());
    assert(!s.acquire(o, 1));
    auto fresh = s.offer(o.file, 7, 1);
    assert(fresh && s.acquire(fresh.value(), 1) && !s.configure(o, playback_format));
    assert(!s.change_session(1, true) && s.change_session(2, false) && !s.offer(o.file, 7, 2));
    assert(s.shutdown() && s.shutdown() && !s.change_session(3, true));
}

void running_progress()
{
    for (unsigned path = 0; path < 3; ++path)
    {
        Fixture f;
        f.run();
        auto& d = f.device;
        assert(d.consume() && d.consume() && f.s.service() && f.s.queued() == refill);
        d.consume_on_submit = path == 2;
        while (d.depth > (d.consume_on_submit ? 1U : 0U))
        {
            assert(d.consume());
        }
        const auto status = path == 1 ? f.s.drain(f.owner) : f.write();
        assert(status.code() == StatusCode::broken_pipe && f.s.state() == State::xrun);
        const auto p = f.s.progress();
        assert(p.submitted == target * period_frames && p.completed == p.submitted && !p.discarded);
        assert(p.missed_refills == 1 && !p.underruns && d.stops == 1 && d.last_discard);
    }
    Fixture f;
    f.run();
    assert(f.device.consume() && f.write() && f.s.queued() == target);
    assert(f.device.consume() && f.s.drain(f.owner) && f.s.queued() == target - 1);
}

void stop_position()
{
    for (bool race : {false, true})
    {
        Fixture f;
        auto& d = f.device;
        d.completed = ~u64{} - period_frames + 1;
        f.run();
        assert(d.consume() && d.consume());
        d.consume_on_stop = race;
        assert(f.s.drop(f.owner));
        const auto p = f.s.progress();
        assert(p.submitted == 4800 && p.completed == (race ? 2880 : 1920));
        assert(p.discarded == p.submitted - p.completed && !d.depth);

        d.consume_on_stop = false;
        assert(f.s.prepare(f.owner) && f.write() && f.s.drop(f.owner));
        assert(f.s.progress().completed == p.completed && f.s.progress().discarded == p.discarded + period_frames);
    }
    for (unsigned path = 0; path < 4; ++path)
    {
        Fixture f;
        f.run();
        f.device.uncertain_on_stop = true;
        assert(f.device.consume());
        if (path == 0)
        {
            assert(f.s.release(f.owner));
        }
        else if (path == 1)
        {
            assert(f.s.change_session(2, false));
        }
        else if (path == 2)
        {
            assert(f.s.shutdown());
        }
        else
        {
            f.device.fail_stop = f.device.fail_reset = true;
            assert(!f.s.drop(f.owner) && !f.s.shutdown() && f.device.depth == target - 1);
        }
        const auto p = f.s.progress();
        assert(p.uncertain && !p.discarded && p.completed == (path == 3 ? 0 : period_frames));
    }
    for (u64 invalid : {u64{1}, u64{periods * period_frames}, ~u64{}})
    {
        Fixture f;
        f.run();
        f.device.completed = invalid;
        assert(!f.s.drop(f.owner) && f.s.state() == State::lost && f.device.resets == 1);
    }
}

void published_exhaustion()
{
    // The device cannot tag a delayed event from the preceding stream.
    Fixture successor;
    successor.run();
    auto& device = successor.device;
    assert(successor.s.drain(successor.owner));
    while (device.depth)
    {
        assert(device.consume());
    }
    assert(successor.s.service() && successor.s.state() == State::configured);
    assert(successor.s.prepare(successor.owner));
    for (unsigned i = 0; i < target; ++i)
    {
        assert(successor.write());
    }
    assert(successor.s.start(successor.owner));
    assert(device.post({device.tokens[device.head], 0, Outcome::underrun}));
    assert(successor.s.service() && successor.s.state() == State::running && device.depth == target);
    assert(successor.s.drain(successor.owner));
    assert(device.post({device.tokens[device.head], 0, Outcome::underrun}));
    assert(successor.s.service() && successor.s.state() == State::draining && device.depth == target);
    assert(successor.s.drop(successor.owner));

    for (unsigned path = 0; path < 5; ++path)
    {
        Fixture f;
        f.run();
        auto& d = f.device;
        d.xrun_on_stop = true;
        if (path != 1)
        {
            assert(f.s.drain(f.owner));
        }
        if (path == 2 || path == 3)
        {
            assert(d.post({d.tokens[0], 0, path == 2 ? Outcome::underrun : Outcome::missed_refill}));
        }
        while (d.depth > (path == 4 ? 1U : 0U))
        {
            assert(d.consume());
        }
        if (path == 4)
        {
            d.uncertain_on_stop = true;
            assert(f.s.drop(f.owner) && f.s.state() == State::configured && f.s.progress().uncertain);
        }
        else
        {
            const bool dry = path == 1 || path == 3;
            assert(f.s.service() && f.s.state() == (dry ? State::xrun : State::configured));
            assert(f.s.progress().completed == target * period_frames);
            assert(!dry || f.write().code() == StatusCode::broken_pipe);
        }
        assert(!f.s.progress().underruns && f.s.progress().missed_refills == (path == 1 || path == 3) && d.stops == 1);
        d.xrun_on_stop = false;
        assert(f.s.prepare(f.owner) && !d.flags && f.s.service() && f.s.state() == State::prepared);
        assert(f.s.drop(f.owner) && !f.s.progress().underruns);
    }
}

void terminal_batches()
{
    for (unsigned fault = 0; fault < 4; ++fault)
    {
        Fixture f;
        f.run();
        auto& d = f.device;
        const auto token = d.tokens[0];
        assert(d.post({token, 0, Outcome::underrun}));
        if (fault == 1)
        {
            assert(d.post({token, 0, Outcome::lost}));
        }
        if (fault == 2)
        {
            assert(d.post({token, 1, Outcome::consumed}));
        }
        if (fault == 3)
        {
            assert(d.post({{token.epoch, token.serial + periods}, period_frames, Outcome::consumed}));
        }
        assert(d.consume() && d.post({token, period_frames, Outcome::consumed}) && d.consume());
        assert(f.s.service().ok() == !fault);
        const auto progress = f.s.progress();
        assert(progress.completed == 2 * period_frames && !progress.discarded);
        assert(progress.uncertain == bool(fault));
        if (fault)
        {
            assert(f.s.state() == State::lost && !d.stops && d.resets == 1);
        }
        else
        {
            assert(f.s.state() == State::running && !d.stops && !d.resets && !progress.underruns && d.depth == 3);
        }
    }
}

void idle_loss()
{
    for (unsigned phase = 0; phase < 4; ++phase)
    {
        Fixture f;
        if (phase == 0)
        {
            assert(f.s.release(f.owner));
        }
        if (phase == 2)
        {
            assert(f.s.configure(f.owner, playback_format));
        }
        if (phase == 3)
        {
            f.run();
            assert(f.device.post({f.device.tokens[0], 0, Outcome::missed_refill}) && f.s.service());
        }
        const auto epoch = f.s.epoch();
        assert(f.device.post({{epoch - 1, 0}, 0, Outcome::lost}) && f.s.service() && f.s.present());
        assert(f.device.post({{epoch, 0}, 0, Outcome::lost}) && !f.s.service());
        assert(f.s.state() == State::lost && !f.s.admitted() && !f.s.offer(&f, 7, 1) && f.device.resets == 1);
    }
    Fake device;
    Service s;
    assert(s.attach(device, "idle") && device.post({{}, 0, Outcome::lost}));
    assert(!s.service() && !s.present() && !s.change_session(1, true));
}

void failures()
{
    for (bool stuck : {false, true})
    {
        Fixture f;
        f.run();
        f.device.busy_reset = true;
        assert(f.device.post({f.device.tokens[0], 0, Outcome::lost}));
        assert(!f.s.service() && f.device.resets == 1 && !f.s.present());
        f.device.busy_reset = stuck;
        assert(f.s.shutdown().ok() == !stuck && f.device.resets == 2);
        f.device.busy_reset = false;
        assert(f.s.shutdown().ok() == !stuck && f.device.resets == 2);
        assert(f.s.state() == State::lost && !f.s.admitted() && !f.s.offer(&f, 7, 1));
    }
    for (unsigned i = 0; i < 8; ++i)
    {
        Fixture f;
        auto& s = f.s;
        auto& d = f.device;
        auto o = f.owner;
        d.fail_configure = i == 0;
        d.fail_submit = i == 1;
        d.fail_start = i == 2;
        d.fail_stop = i == 3;
        d.fail_reset = i == 3;
        assert(s.configure(o, playback_format));
        if (s.prepare(o))
        {
            for (unsigned n = 0; n < target && f.write(); ++n)
            {
            }
            if (s.start(o))
            {
                switch (i)
                {
                    case 3:
                        assert(!s.change_session(2, true) && d.depth == target);
                        break;
                    case 4:
                        d.lost = true;
                        break;
                    case 5:
                        d.oversize = true;
                        break;
                    case 6:
                        assert(d.post({d.tokens[0], 1, Outcome::consumed}));
                        break;
                    case 7:
                        assert(d.post({d.tokens[0], 0, Outcome::lost}));
                        break;
                    default:
                        assert(false);
                }
                assert(!s.service());
            }
        }
        assert(s.state() == State::lost && d.resets == 1 && !s.present() && !s.admitted());
        assert(!s.prepare(o) && !s.offer(o.file, 7, 1) && s.shutdown().ok() == !d.fail_reset);
    }
    Fixture f;
    f.run();
    assert(f.device.post({f.device.tokens[0], 0, Outcome::missed_refill}));
    assert(f.s.service() && f.s.state() == State::xrun && f.s.progress().missed_refills == 1);
    assert(f.write().code() == StatusCode::broken_pipe && f.s.prepare(f.owner));
    assert(f.s.release(f.owner));
    f.device.fail_reset = true;
    assert(!f.s.shutdown() && !f.s.shutdown() && f.device.resets == 1);
}

// The device may have played everything while retaining all TX heads.
void publication_boundary()
{
    for (bool drain : {false, true})
    {
        Fixture f;
        f.run();
        auto& d = f.device;
        for (unsigned i = 0; i < target; ++i)
        {
            assert(d.take());
        }
        for (unsigned i = 1; i < target; ++i)
        {
            assert(d.publish());
        }
        assert(drain ? f.s.drain(f.owner) : f.write());
        assert(f.s.queued() == (drain ? 1 : 2));
        assert(d.publish() && f.s.service());
        assert(f.s.state() == (drain ? State::configured : State::running));
        assert(f.s.progress().completed == target * period_frames);
        if (!drain)
        {
            assert(d.post({{f.s.epoch(), 0}, 0, Outcome::missed_refill}));
            assert(f.s.service() && f.s.state() == State::xrun);
            assert(f.s.progress().missed_refills == 1 && !f.s.progress().underruns);
        }
    }
}

// Independent queue depth, phase and file model. Each loss needs a fresh device.
void random_model()
{
    std::mt19937 random(0x53ab17);
    unsigned starts{}, gaps{}, drains{}, losses{}, exits{}, shutdowns{};
    unsigned delayed{}, withheld{}, late{}, dry_refills{}, dry_drains{};
    for (unsigned trial = 0; trial < 500; ++trial)
    {
        Fake device;
        device.uncertain_on_stop = true;
        Service s;
        assert(s.attach(device, "fake"));
        Owner owner{};
        u64 session = 1;
        assert(s.change_session(session, true));
        State state = State::idle;
        u32 queued = 0, played = 0, unresolved = 0;
        u64 completed = 0;
        bool silent = false;
        unsigned file{};
        for (unsigned step = 0; step < 500; ++step)
        {
            const auto choice = random() % 32;
            const bool active = state == State::running || state == State::draining;
            if (active && played < queued && random() % 2)
            {
                const auto count = 1 + random() % (queued - played);
                for (unsigned i = 0; i < count; ++i)
                {
                    assert(device.take());
                }
                played += count;
                ++delayed;
            }
            if (state == State::idle)
            {
                owner = s.offer(&file, 1, session).value();
                assert(s.acquire(owner, session));
                state = State::acquired;
                completed = unresolved = 0;
            }
            else if (state == State::acquired)
            {
                assert(s.configure(owner, playback_format));
                state = State::configured;
            }
            else if (state == State::configured || state == State::xrun)
            {
                assert(s.prepare(owner));
                state = State::prepared;
                silent = random() % 4 == 0;
                if (unresolved)
                {
                    completed = unresolved = 0;
                }
            }
            else if (active && choice == 31)
            {
                assert(s.drop(owner));
                state = State::configured;
                withheld += silent && played;
                unresolved = queued;
                played = queued = 0;
            }
            else if (choice == 0)
            {
                assert(s.change_session(++session, true));
                state = State::idle;
                unresolved = active ? queued : 0;
                played = queued = 0;
            }
            else if (choice == 1 || choice == 2)
            {
                // Last close and process exit both surrender the lease.
                exits += choice == 2;
                assert(s.release(owner));
                state = State::idle;
                unresolved = active ? queued : 0;
                played = queued = 0;
            }
            else if (choice == 3 && step > 350)
            {
                device.lost = true;
                assert(!s.service() && s.state() == State::lost && !device.running);
                ++losses;
                break;
            }
            else if (choice == 4 && step > 350)
            {
                assert(s.shutdown() && !device.running);
                ++shutdowns;
                break;
            }
            else if (state == State::prepared && queued >= target)
            {
                assert(s.start(owner));
                state = State::running;
                ++starts;
            }
            else if (state == State::running && choice < 9)
            {
                assert(s.drain(owner));
                state = State::draining;
                ++drains;
                dry_drains += played == queued;
            }
            else if (state == State::draining || (state == State::running && choice < 22))
            {
                const auto count = silent ? 0U : random() % (played + 1);
                late += count != 0;
                for (unsigned i = 0; i < count; ++i)
                {
                    assert(device.publish());
                }
                assert(s.service());
                played -= count;
                queued -= count;
                completed += count * period_frames;
                if (!queued)
                {
                    gaps += state == State::running;
                    state = state == State::running ? State::xrun : State::configured;
                }
            }
            else
            {
                dry_refills += active && played == queued && queued < periods;
                assert(s.write(owner, s.epoch(), pcm).ok() == (queued < periods));
                if (queued < periods)
                {
                    ++queued;
                }
            }
            assert(s.state() == state && queued == s.queued() && queued == device.depth);
            auto p = s.progress();
            assert(device.held == played && p.completed == completed && p.uncertain == bool(unresolved));
            assert(p.submitted - p.completed - p.discarded == (queued + unresolved) * period_frames);
            assert(
                s.writable()
                == ((state == State::prepared && queued < periods) || (state == State::running && queued <= refill))
            );
        }
    }
    assert(delayed && late && withheld && dry_refills && dry_drains);
    assert(starts && gaps && drains && losses && exits && shutdowns);
}
} // namespace

int main()
{
    published_exhaustion();
    assert(model::check_playback());
    assert(!attach_module_playback("missing") && !lifecycle);
    published.format.rate = 44100;
    assert(!attach_module_playback("virtio-snd0") && !references && !lifecycle);
    published.format = playback_format;
    assert(attach_module_playback("virtio-snd0"));
    assert(!attach_module_playback("virtio-snd0") && references == 1);
    // Simulate the next boot hook failing before character registration.
    assert(lifecycle && lifecycle.exit && lifecycle.revoke && lifecycle.last_close);
    assert(!fs::kernel_module_files.find_node(-1, "audio0"));
    assert(lifecycle.shutdown() && references == 1 && published.resets == 1);
    assert(lifecycle.shutdown() && published.resets == 1);
    Progress p{};
    p.completed = ~u64{} - period_frames + 1;
    p.consume();
    assert(!p.completed);
    transitions();
    running_progress();
    stop_position();
    terminal_batches();
    idle_loss();
    failures();
    publication_boundary();
    random_model();
    std::puts("PASS audio playback model, counted attachment and randomized queue");
}
