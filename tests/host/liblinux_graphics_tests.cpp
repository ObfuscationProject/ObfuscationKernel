// The graphics service of a driver domain with a model of the domain in a thread of its own. The
// service's lock, waits and copies are the host's, and every program is a thread of the test.
#include "domain/graphics.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace ok;
using namespace ok::domain;

namespace
{
constexpr u32 blocking = 0x100, quick = 0x101, copying = 0x102, handing = 0x103, finding = 0x104, stuck = 0x105,
              closing = 0x106;

struct TestHost
{
    using Lock = std::mutex;
    using Guard = std::lock_guard<std::mutex>;

    enum class Wait : u8
    {
        done,
        timeout,
        signal
    };

    std::atomic<u32> file_wakes{}, zapped{}, objects{}, gone_thread{}, stopped_thread{}, redrawn{};
    // Runs once in the calling thread, between an answer and its collection.
    static inline thread_local std::function<void()> answered{};
    std::atomic<bool> signal{}, spoiled{};
    std::map<i32, std::unique_ptr<ModuleFile>> table{};
    std::mutex table_lock{};
    std::function<void(ModuleFile&)> release{};

    void wake_worker()
    {
    }

    void wake_place(usize)
    {
    }

    void wake_file(ModuleFile*)
    {
        ++file_wakes;
    }

    template <class Ready>
    Wait await(usize, Ready ready, bool signals)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        while (!ready())
        {
            if (signals && signal)
            {
                return Wait::signal;
            }
            if (std::chrono::steady_clock::now() > end)
            {
                return Wait::timeout;
            }
            std::this_thread::yield();
        }
        if (const auto act = std::exchange(answered, {}))
        {
            act();
        }
        return Wait::done;
    }

    template <class Ready>
    void job(Ready ready)
    {
        static_cast<void>(await(0, ready, false));
    }

    bool stopped(const ModuleCall& call)
    {
        return call.tid == stopped_thread;
    }

    void redraw()
    {
        ++redrawn;
    }

    bool alive(const ModuleCall& call)
    {
        return call.tid != gone_thread;
    }

    void name(const ModuleCall&, char (&out)[16])
    {
        std::memcpy(out, "test", 5);
    }

    bool copy_in(const ModuleCall&, void* to, uptr from, usize size)
    {
        return from >= 4096 && std::memcpy(to, reinterpret_cast<const void*>(from), size);
    }

    bool copy_out(const ModuleCall&, uptr to, const void* from, usize size)
    {
        return to >= 4096 && std::memcpy(reinterpret_cast<void*>(to), from, size);
    }

    i64 reserve(const ModuleCall&, void* record, u32, ModuleFile*& file)
    {
        const std::lock_guard guard(table_lock);
        i32 fd = 3;
        while (table.contains(fd))
        {
            ++fd;
        }
        file = (table[fd] = std::make_unique<ModuleFile>()).get();
        file->private_data = record;
        return fd;
    }

    void cancel(const ModuleCall&, i32 fd)
    {
        std::unique_ptr<ModuleFile> file;
        {
            const std::lock_guard guard(table_lock);
            file = std::move(table[fd]);
            table.erase(fd);
        }
        release(*file);
    }

    template <class Use>
    void with_file(const ModuleCall&, i32 fd, Use use)
    {
        const std::lock_guard guard(table_lock);
        use(table.contains(fd) ? table[fd]->private_data : nullptr);
    }

    void zap(const void*)
    {
        ++zapped;
    }

    template <class T>
    T* make()
    {
        ++objects;
        return new T{};
    }

    template <class T>
    void drop(T* object)
    {
        --objects;
        delete object;
    }
};

using Screens = Graphics<TestHost>;

struct View
{
    uptr open(const PageSets::Set&)
    {
        return LL_VIEW_BASE;
    }

    void close(uptr address, usize)
    {
        assert(address == LL_VIEW_BASE);
    }
};

// The memory of a small machine.
struct Ram
{
    static constexpr usize pages = 600;
    alignas(65536) std::array<std::byte, pages * LL_PAGE> ram{};
    memory::FrameMetadataStorage<pages> metadata;
    memory::FrameAllocator frames;
    memory::SlabAllocator slab;
    memory::ModuleMemory memory;

    Ram()
    {
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
        assert(frames.initialize({&region, 1}, LL_PAGE, metadata.bytes));
        assert(slab.initialize(frames, 64, 0));
        assert(memory.bind(frames, &slab, 0) && memory.open(memory::kernel_memory_slot));
    }
};

// A driver that serves files 1, 2... Its answers follow from the command.
struct Domain
{
    Screens& service;
    TestHost* service_host{};
    GraphicsRegion region{};
    View view{};
    std::thread thread{};
    std::atomic<bool> stop{}, unblock{}, pause{};
    std::atomic<u32> files{}, open{}, waiting{}, cancels{}, polls{}, shown{}, maps{}, ready{module_poll_out};
    std::atomic<u64> area{};
    std::vector<ll_message> held{};
    // Keeps the answer to one question about readiness back.
    std::atomic<bool> late{}, late_asked{};
    ll_message late_poll{};
    u32 late_mask{};
    u32 set{};
    i64 pending_fd{-1};

    Domain(Screens& s, TestHost& host)
        : service(s)
        , service_host(&host)
    {
    }

    ll_message call(u16 operation, u32 place, u64 value = 0, u64 auxiliary = 0, u32 length = 0, u32 flags = 0)
    {
        ll_message r{};
        r.operation = operation;
        r.offset = place;
        r.value = value;
        r.auxiliary = auxiliary;
        r.length = length;
        r.flags = flags;
        assert(service.call(r, view));
        return r;
    }

    void reply(u32 place, i64 value, u64 auxiliary = 0, u32 flags = 0)
    {
        call(LL_REPLY, place, static_cast<u64>(value), auxiliary, 0, flags);
    }

    void ioctl(const ll_message& event, const ll_request_record& record)
    {
        const u32 place = event.offset;
        switch (record.command)
        {
            case blocking:
            case stuck:
                held.push_back(event);
                ++waiting;
                return;
            case copying:
            {
                const auto in = call(LL_COPY_IN, place, record.argument, 0, 8);
                if (in.status)
                {
                    return reply(place, -14);
                }
                for (u32 i = 0; i < 8; ++i)
                {
                    region.window[i] ^= 0xff;
                }
                return reply(place, call(LL_COPY_OUT, place, record.argument, 0, 8).status ? -14 : 7);
            }
            case handing:
            {
                const auto fd = call(LL_FD_RESERVE, place);
                assert(!fd.status);
                if (record.argument)
                {
                    call(LL_FD_CANCEL, place, fd.value);
                    return reply(place, -22);
                }
                ++open;
                call(LL_FD_INSTALL, place, fd.value, ++files);
                return reply(place, static_cast<i64>(fd.value));
            }
            case closing:
            {
                const auto fd = call(LL_FD_RESERVE, place);
                assert(!fd.status);
                service_host->cancel({}, static_cast<i32>(fd.value));
                ++open;
                call(LL_FD_INSTALL, place, fd.value, ++files);
                return reply(place, -9);
            }
            case finding:
            {
                const auto file = call(LL_FD_FIND, place, record.argument);
                return reply(place, file.status ? -9 : static_cast<i64>(file.auxiliary));
            }
            default:
                return reply(place, record.command == quick ? record.file : -25);
        }
    }

    void turn(const ll_message& event)
    {
        const auto record = region.requests[event.offset];
        if (event.operation == LL_CANCEL)
        {
            ++cancels;
            for (usize i = 0; i < held.size(); ++i)
            {
                if (held[i].offset == event.offset && held[i].auxiliary == event.auxiliary && record.command != stuck)
                {
                    held.erase(held.begin() + static_cast<long>(i));
                    return reply(event.offset, -512);
                }
            }
            return;
        }
        assert(event.operation == LL_REQUEST && event.auxiliary == record.number);
        switch (record.kind)
        {
            case LL_FILE_OPEN:
                if ((record.argument & 0xfffff) == 9)
                {
                    return reply(event.offset, -13);
                }
                ++open;
                return reply(event.offset, ++files);
            case LL_FILE_RELEASE:
                assert(record.length == 1);
                --open;
                return;
            case LL_FILE_IOCTL:
                assert(!std::strcmp(record.name, "test"));
                return ioctl(event, record);
            case LL_FILE_READ:
                assert(record.flags & 0x800);
                return reply(event.offset, ready & module_poll_in ? 5 : -11);
            case LL_FILE_POLL:
            {
                const u32 mask = ready;
                if (late)
                {
                    late_poll = event;
                    late_mask = mask;
                    late_asked = true;
                    ++polls;
                    return;
                }
                ++polls;
                return reply(event.offset, mask);
            }
            case LL_FILE_MAP:
                ++maps;
                if (record.offset == 0x100000)
                {
                    return reply(event.offset, 90, 0xf0000000);
                }
                return reply(event.offset, 80 + maps, u64{set} << 32 | 1, LL_MAP_SET | LL_MAP_WRITE);
            case LL_MAP_RELEASE:
                --maps;
                return;
            case LL_SCREEN_SHOW:
                area += (record.length & 0xffffffff) * (record.length >> 32);
                ++shown;
                return reply(event.offset, 0);
            default:
                assert(false);
        }
    }

    void run()
    {
        service.begin(region);
        const auto got = call(LL_PAGES_GET, LL_NOBODY, 0, 0, 4);
        assert(!got.status && got.value);
        set = static_cast<u32>(got.value);
        service.serve();
        thread = std::thread(
            [this]
            {
                while (!stop)
                {
                    ll_message event{};
                    if (!pause && service.news(event))
                    {
                        turn(event);
                    }
                    if (unblock.exchange(false))
                    {
                        for (const auto& old : std::exchange(held, {}))
                        {
                            reply(old.offset, 42);
                        }
                    }
                    if (!late && late_poll.operation)
                    {
                        reply(std::exchange(late_poll, {}).offset, late_mask);
                    }
                    std::this_thread::yield();
                }
            }
        );
    }

    void join()
    {
        stop = true;
        thread.join();
        stop = false;
        held.clear();
    }
};

template <class Condition>
void eventually(Condition condition)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!condition())
    {
        assert(std::chrono::steady_clock::now() < end);
        std::this_thread::yield();
    }
}

ModuleCall caller(u32 tid)
{
    return {
        .space = nullptr,
        .pid = tid / 100,
        .tid = tid,
        .uid = tid,
        .gid = 0,
        .euid = tid,
        .egid = 0,
        .flags = 0,
        .reserved = 0
    };
}

// What the runtime does with a call that asks for sleep.
i64 ioctl(Screens& service, ModuleFile& file, const ModuleCall& call, u32 command, uptr argument = 0)
{
    for (;;)
    {
        const auto result = service.ioctl(file, call, command, argument);
        if (result > call_parks || result <= call_parks - i64{ModuleCallParking::waits})
        {
            return result;
        }
        std::this_thread::yield();
    }
}

i64 map(Screens& service, ModuleFile& file, const ModuleCall& call, const ModuleMapRequest& request, ModuleMapping& out)
{
    for (;;)
    {
        const auto result = service.map(file, call, request, out);
        if (result > call_parks)
        {
            return result;
        }
        std::this_thread::yield();
    }
}
} // namespace

void graphics_tests()
{
    auto ram = std::make_unique<Ram>();
    TestHost host;
    auto service = std::make_unique<Screens>(host);
    service->sets().bind(ram->memory);
    host.release = [&](ModuleFile& file) { service->release(file); };
    const auto free = [&] { return ram->frames.free_frames() + ram->slab.page_account().used(); };
    const usize all = free();
    auto domain = std::make_unique<Domain>(*service, host);
    const auto one = caller(101), two = caller(202);
    ModuleFile a{}, b{}, c{};
    assert(service->open(a, one, 0) == -19);
    domain->run();
    assert(service->attached() && !service->open(a, one, 0) && !service->open(b, two, 0));
    assert(service->open(c, one, 9) == -13);
    assert(ioctl(*service, a, one, quick) == 1 && ioctl(*service, b, two, quick) == 2);

    // Copies and descriptors belong to the calling thread.
    u64 word = 0x0123456789abcdef;
    assert(ioctl(*service, a, one, copying, reinterpret_cast<uptr>(&word)) == 7 && word == ~u64{0x0123456789abcdef});
    assert(ioctl(*service, a, one, copying, 8) == -14);
    const auto fd = ioctl(*service, a, one, handing);
    assert(fd == 3 && ioctl(*service, a, one, finding, 3) == 3 && ioctl(*service, a, one, finding, 4) == -9);
    assert(ioctl(*service, *host.table[3], one, quick) == 3);
    assert(ioctl(*service, a, one, handing, 1) == -22 && host.table.size() == 1);
    host.cancel(one, 3);
    eventually([&] { return domain->open == 2; });

    // A long call sleeps, and others go on. A signal reaches the driver, whose answer counts.
    std::atomic<i64> result{};
    std::thread sleeper([&] { result = ioctl(*service, a, one, blocking); });
    eventually([&] { return domain->waiting == 1; });
    assert(ioctl(*service, b, two, quick) == 2 && !result);
    domain->unblock = true;
    sleeper.join();
    assert(result == 42);
    host.signal = true;
    assert(ioctl(*service, a, one, blocking) == -512 && domain->cancels >= 1);
    host.signal = false;

    // The thread comes back with another call. The old one is cancelled and its answer lost.
    const u32 cancels = domain->cancels, waiting = domain->waiting;
    assert(service->ioctl(a, one, blocking, 1) <= call_parks);
    // One that the driver has not seen yet would need no cancel.
    eventually([&] { return domain->waiting == waiting + 1; });
    assert(ioctl(*service, a, one, quick) == 1);
    eventually([&] { return domain->cancels == cancels + 1; });
    // The thread is gone, with nobody left to come back.
    assert(service->ioctl(a, one, blocking, 1) <= call_parks);
    eventually([&] { return domain->waiting == waiting + 2; });
    host.gone_thread = one.tid;
    eventually([&] { return domain->cancels == cancels + 2; });
    host.gone_thread = 0;

    // Many files that nobody asks anything about.
    for (u32 i = 0; i < 3 * LL_REQUESTS; ++i)
    {
        assert(!service->open(c, one, 0));
        service->release(c);
    }
    eventually([&] { return domain->open == 2; });
    assert(ioctl(*service, a, one, closing) == -9);
    eventually([&] { return domain->open == 2; });
    {
        // One user leaves files to others.
        std::vector<std::unique_ptr<ModuleFile>> all_files;
        const auto greedy = caller(505);
        for (;;)
        {
            auto file = std::make_unique<ModuleFile>();
            if (service->open(*file, greedy, 0))
            {
                break;
            }
            all_files.push_back(std::move(file));
        }
        assert(all_files.size() == Screens::user_files && !service->open(c, two, 0));
        service->release(c);
        for (auto& file : all_files)
        {
            service->release(*file);
        }
        eventually([&] { return domain->open == 2; });
    }

    // Threads that exit before they take their answers.
    const auto exits = [&](auto done)
    {
        return [&, done]
        {
            host.gone_thread = one.tid;
            eventually(done);
        };
    };
    std::atomic<u32> turns{};
    TestHost::answered = exits([&] { return ++turns > 100'000; });
    assert(service->open(c, one, 0) == -4);
    host.gone_thread = 0;
    eventually([&] { return domain->open == 2; });
    turns = 0;
    TestHost::answered = exits([&] { return ++turns > 100'000; });
    assert(service->open(c, one, 9) == -4);
    host.gone_thread = 0;
    ModuleMapping lost{};
    const ModuleMapRequest page{.offset = 0x2000, .length = LL_PAGE, .protection = 3, .flags = 1};
    TestHost::answered = exits([&] { return domain->maps == 0; });
    assert(map(*service, a, one, page, lost) == -4 && service->sets().total() == 4);
    host.gone_thread = 0;
    eventually([&] { return !host.objects; });

    // A stopped program does not hold up the driver. Its call ends as if a signal had come.
    domain->pause = true;
    assert(service->ioctl(a, one, copying, reinterpret_cast<uptr>(&word)) <= call_parks);
    host.stopped_thread = one.tid;
    domain->pause = false;
    assert(ioctl(*service, b, two, quick) == 2);
    host.stopped_thread = 0;
    assert(ioctl(*service, a, one, copying, reinterpret_cast<uptr>(&word)) == -4);

    // Readiness is asked for without a wait, and a wake asks again.
    host.file_wakes = 0;
    assert(!service->poll(a));
    eventually([&] { return host.file_wakes == 1; });
    assert(service->poll(a) == module_poll_out && domain->polls == 1);
    assert(service->read(a, one, 0x10000, 64) == -11);
    eventually([&] { return host.file_wakes >= 2; });
    domain->ready = module_poll_in;
    service->read(a, one, 0x10000, 64);
    eventually([&] { return service->poll(a) == module_poll_in; });

    domain->ready = 0;
    service->read(a, one, 0x10000, 64);
    const u32 polls = domain->polls;
    host.file_wakes = 0;
    assert(service->read(a, one, 0x10000, 64) == -11);
    eventually([&] { return domain->polls > polls; });
    assert(ioctl(*service, a, one, quick) == 1 && !host.file_wakes);

    // An answer from before a read counts no more, even if it comes after it.
    domain->ready = module_poll_in;
    assert(ioctl(*service, a, one, quick) == 1);
    domain->late = true;
    eventually(
        [&]
        {
            service->poll(a);
            return domain->late_asked.load();
        }
    );
    assert(service->read(a, one, 0x10000, 64) == 5);
    domain->ready = 0;
    const u32 asked = domain->polls;
    domain->late = false;
    eventually(
        [&]
        {
            assert(!service->poll(a));
            return domain->polls > asked;
        }
    );
    assert(!service->poll(a));

    // Mappings show pages of a set and keep them.
    ModuleMapping mapping{};
    const ModuleMapRequest wish{.offset = 0x2000, .length = 2 * LL_PAGE, .protection = 3, .flags = 1};
    const u32 before = host.objects;
    domain->pause = true;
    // A long mmap sleeps like an ioctl. It comes back to its one object, and another one starts anew.
    assert(service->map(a, one, page, mapping) <= call_parks && host.objects == before + 1);
    assert(service->map(a, one, wish, mapping) <= call_parks && service->map(a, one, wish, mapping) <= call_parks);
    domain->pause = false;
    assert(!map(*service, a, one, wish, mapping) && !mapping.read_only);
    eventually([&] { return host.objects == before + 1; });
    uptr address{};
    u32 memory{};
    assert(!service->fault(mapping.object, 1, address, memory) && address && memory == LL_CACHED);
    assert(service->fault(mapping.object, 2, address, memory) == -14);
    assert(map(*service, a, one, {.offset = 0x100000, .length = LL_PAGE, .protection = 1, .flags = 1}, mapping) == -19);
    eventually([&] { return domain->maps == 1; });
    service->map_open(mapping.object);
    service->map_close(mapping.object);
    assert(domain->maps == 1);
    ModuleMapping second{};
    assert(!map(*service, a, one, wish, second));
    service->map_close(second.object);
    eventually([&] { return domain->maps == 1; });

    // The picture.
    const auto show = [&](u32 serial)
    {
        domain->join();
        domain->region.screen = {
            .serial = serial,
            .width = 32,
            .height = 16,
            .pitch = 256,
            .format = 0,
            .refresh = 60,
            .set = domain->set,
            .reserved = 0
        };
        domain->call(LL_SCREEN_NEW, LL_NOBODY);
    };
    assert(!service->hold_picture().set);
    show(1);
    domain->stop = false;
    domain->thread = std::thread(
        [&]
        {
            while (!domain->stop)
            {
                ll_message event{};
                if (service->news(event))
                {
                    domain->turn(event);
                }
            }
        }
    );
    eventually([&] { return domain->shown == 1; });
    assert(domain->area == 32 * 16);
    const auto picture = service->hold_picture();
    assert(picture.set && picture.screen.width == 32);
    service->show(picture, 4, 4, 2, 3);
    eventually([&] { return domain->shown == 2; });
    assert(domain->area == 32 * 16 + 6);

    // More requests than one process may have.
    std::vector<ModuleCall> many;
    for (u32 i = 0; i < Screens::process_places + 1; ++i)
    {
        many.push_back(caller(300));
        many.back().tid = 1000 + i;
        assert(service->ioctl(b, many.back(), stuck, i) <= call_parks);
    }
    assert(ioctl(*service, a, one, quick) == 1);

    // The driver ends between an answer and its collection.
    TestHost::answered = [&]
    {
        domain->join();
        service->end();
    };
    ModuleMapping lost_too{};
    const u32 objects = host.objects;
    assert(map(*service, a, one, page, lost_too) == -5 && host.objects == objects);

    // The end of the driver: sleepers get an error, files stay errors, mapped memory stays.
    assert(service->ioctl(b, many[0], stuck, 0) == -5 && service->ioctl(b, many.back(), stuck, many.size() - 1) == -19);
    for (u32 i = 1; i < Screens::process_places; ++i)
    {
        assert(service->ioctl(b, many[i], stuck, i) == -5);
    }
    service->retire(false);
    assert(!service->hold_picture().set && service->poll(a) == (module_poll_err | module_poll_hup));
    assert(ioctl(*service, a, one, quick) == -19 && map(*service, a, one, wish, second) == -19);
    ModuleFile late{};
    assert(service->open(late, one, 0) == -19 && !late.private_data);
    assert(!service->fault(mapping.object, 0, address, memory) && service->sets().total() == 4);
    service->map_close(mapping.object);
    assert(!service->sets().total() && !host.objects);
    service->release(a);
    service->release(b);

    // The next one has its own numbers.
    domain = std::make_unique<Domain>(*service, host);
    domain->run();
    ModuleFile d{};
    assert(!service->open(d, one, 0) && ioctl(*service, d, one, quick) == 1);
    domain->join();
    const u32 zapped = host.zapped;
    ModuleMapping third{};
    domain->run();
    assert(!service->open(a, one, 0) && !map(*service, a, one, wish, third));
    domain->join();
    domain->call(LL_FILE_UNMAP, LL_NOBODY, 0, 0x2000);
    assert(host.zapped == zapped);
    domain->call(LL_FILE_UNMAP, LL_NOBODY, 0x3000, 0x1000);
    assert(host.zapped == zapped + 1 && service->fault(third.object, 0, address, memory) == -14);
    service->map_close(third.object);
    ll_message bad{};
    bad.operation = LL_REPLY;
    bad.offset = 5;
    assert(!service->call(bad, domain->view));
    bad.operation = LL_PAGES_PUT;
    bad.offset = LL_NOBODY;
    bad.value = 77777;
    assert(!service->call(bad, domain->view));
    service->end();
    service->retire(false);
    service->release(a);
    service->release(d);
    assert(!service->sets().total() && !host.objects && free() == all);
}
