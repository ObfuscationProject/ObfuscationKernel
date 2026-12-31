#pragma once

#include "function.hpp"
#include "ok/core/module_files.hpp"
#include "pages.hpp"

#include <utility>

namespace ok::domain
{
// What a graphics domain shares with the kernel: the records, then the window for copies.
struct GraphicsRegion : ll_graphics
{
    u8 unused[LL_WINDOW_OFFSET - sizeof(ll_graphics)]{};
    u8 window[LL_WINDOW]{};
};

static_assert(sizeof(GraphicsRegion) == LL_GRAPHICS_BYTES);
using GraphicsStorage = FunctionStorage<GraphicsRegion>;

// What an ioctl returns when its answer may take long. The thread sleeps on the place of its request
// and comes back with the same call.
inline constexpr i64 call_parks = ModuleCallParking::parks;
static_assert(LL_REQUESTS < ModuleCallParking::waits);

// The kernel's half of the graphics service: requests of programs and of the kernel itself, open
// files, mappings and the picture of the native desktop. Programs enter on any CPU, the domain's
// worker on CPU 0. Host supplies what only a kernel has:
//   Lock, Guard            a spin lock for the tables
//   wake_worker()          the domain has something to do
//   wake_place(place)      the thread behind a request has something to do
//   wake_file(file)        readiness of a file changed
//   await(place, ready, signals)  the calling thread waits in place for a short time. False when
//                          the time is over, interrupted when a signal came
//   job(ready)             the worker waits until ready() or about 20 ms
//   alive(call)            the thread still exists
//   stopped(call)          its process is stopped
//   copy_in, copy_out      user memory of the calling process
//   reserve, cancel        descriptors of the calling process
//   with_file(call, fd, use)  use(record) for a file of the service, or use(null). It cannot close meanwhile
//   redraw()               the card shows a new buffer
//   zap(mapping)           removes a mapping's pages from every program
//   make<T>(), drop(T*)    small objects
template <class Host>
class Graphics final
{
    using Guard = typename Host::Guard;
    using Wait = typename Host::Wait;

public:
    static constexpr usize file_capacity = 264;
    // Places that programs leave to the kernel's own requests, and that a process or a user may take.
    static constexpr usize kernel_places = 8, process_places = 24, user_places = 40;
    // The same for files. The kernel needs a record when a descriptor is closed before it is filled.
    static constexpr usize kernel_files = 8, user_files = 192;
    // O_ACCMODE and O_NONBLOCK, which a file keeps.
    static constexpr u32 open_flags = 0x803;
    // How often the worker looks after a thread that has a job, about half a second.
    static constexpr usize job_rounds = 25;

    // One number of the domain in the hands of the kernel. Several may name the same file.
    struct File
    {
        ModuleFile* file{};
        u64 generation{};
        // Zero for a descriptor that is reserved and not filled yet.
        u32 number{};
        u32 ready{}, user{};
        // The request that reserved this file, and its descriptor, until the driver fills it.
        u64 holder{}, descriptor{};
        bool used{}, known{}, asking{}, wanted{}, gone{};
    };

    struct Mapping
    {
        Mapping* next{};
        File* file{};
        u64 generation{}, offset{};
        PageSets::Set* set{};
        u32 number{}, first{}, pages{}, references{};
        u32 memory{};
        bool dead{};
    };

    explicit Graphics(Host& host)
        : host_(host)
    {
    }

    PageSets& sets()
    {
        return sets_;
    }

    [[nodiscard]] bool attached() const
    {
        return live_;
    }

    // ---- Programs ---------------------------------------------------------------

    i64 open(ModuleFile& file, const ModuleCall& call, u32 device)
    {
        auto* record = claim(&file, call);
        if (!record)
        {
            const Guard guard(lock_);
            return live_ ? -23 : -19; // ENFILE or ENODEV
        }
        file.private_data = record;
        const i64 number = ask({.argument = device, .kind = LL_FILE_OPEN, .flags = file.flags}, call, record, false);
        if (number <= 0)
        {
            const Guard guard(lock_);
            if (record->generation == generation_ && (record->number || busy(*record)))
            {
                // The driver has opened it or still may.
                record->file = nullptr;
                record->gone = true;
            }
            else
            {
                *record = {};
            }
            return number ? number : -5;
        }
        return 0;
    }

    // The last reference went. The domain learns of it when nothing uses the file any more.
    void release(ModuleFile& file)
    {
        {
            const Guard guard(lock_);
            auto* record = static_cast<File*>(file.private_data);
            if (!record)
            {
                return;
            }
            record->gone = true;
            record->file = nullptr;
            for (auto& request : requests_)
            {
                // Nobody can come back for these.
                if (request.stage != Stage::free && request.caller && request.file == record)
                {
                    desert(request);
                }
            }
            if (!record->number || record->generation != generation_)
            {
                *record = {};
            }
        }
        host_.wake_worker();
    }

    i64 ioctl(ModuleFile& file, const ModuleCall& call, u32 command, uptr argument)
    {
        auto* record = static_cast<File*>(file.private_data);
#if defined(OK_ENABLE_TEST_POINTS)
        // A test on the primary node can ask the supervisor to end this generation.
        if (command == 0x4c47 && file.major == 226 && !file.minor)
        {
            {
                const Guard guard(lock_);
                if (!live_ || record->generation != generation_)
                {
                    return -19;
                }
                if (call.euid)
                {
                    return -1;
                }
                fault_requested_ = true;
            }
            host_.wake_worker();
            return 0;
        }
#endif
        const i64 result =
            ask({.argument = argument, .kind = LL_FILE_IOCTL, .command = command, .flags = file.flags}, call, record);
        stale(*record);
        return result;
    }

    // The kernel puts a reader to sleep on the file after -EAGAIN. The next answer to a poll wakes it.
    i64 read(ModuleFile& file, const ModuleCall& call, uptr buffer, usize size)
    {
        auto* record = static_cast<File*>(file.private_data);
        constexpr u32 nonblock = 0x800;
        const i64 result =
            ask({.argument = buffer, .length = size, .kind = LL_FILE_READ, .flags = file.flags | nonblock},
                call,
                record,
                false);
        stale(*record);
        if (result == -11)
        {
            static_cast<void>(poll(file));
        }
        return result;
    }

    // Never waits: it answers what the domain said last and asks again when that may be old.
    u32 poll(ModuleFile& file)
    {
        u32 ready{};
        bool ask{};
        {
            const Guard guard(lock_);
            auto* record = static_cast<File*>(file.private_data);
            if (record->generation != generation_)
            {
                return module_poll_err | module_poll_hup;
            }
            ready = record->known ? record->ready : 0;
            ask = !record->known && !record->asking && !record->wanted;
            record->wanted |= ask;
        }
        if (ask)
        {
            host_.wake_worker();
        }
        return ready;
    }

    i64 map(ModuleFile& file, const ModuleCall& call, const ModuleMapRequest& request, ModuleMapping& out)
    {
        auto* record = static_cast<File*>(file.private_data);
        auto* mapping = request.length && request.length / LL_PAGE <= PageSets::pages_max
                            ? host_.template make<Mapping>()
                            : nullptr;
        if (!mapping)
        {
            return -12; // ENOMEM
        }
        *mapping = {
            .file = record,
            .offset = request.offset,
            .pages = static_cast<u32>(request.length / LL_PAGE),
            .references = 1,
        };
        const i64 result =
            ask({.argument = 0,
                 .offset = request.offset,
                 .length = request.length,
                 .kind = LL_FILE_MAP,
                 .flags = request.protection},
                call,
                record,
                true,
                mapping);
        if (result <= 0 || !mapping)
        {
            // Without it the service has kept the object, which the driver may still answer for.
            if (mapping)
            {
                host_.drop(mapping);
            }
            return result < 0 ? result : -5;
        }
        out.object = mapping;
        out.first_page = 0;
        out.read_only = !(mapping->memory & LL_MAP_WRITE);
        return 0;
    }

    i64 fault(void* object, u64 page, uptr& address, u32& memory)
    {
        const Guard guard(lock_);
        const auto& mapping = *static_cast<const Mapping*>(object);
        if (mapping.dead || page >= mapping.pages)
        {
            return -14; // EFAULT
        }
        address = PageSets::at(*mapping.set, mapping.first + static_cast<usize>(page));
        memory = mapping.memory & LL_MAP_MEMORY;
        return 0;
    }

    void map_open(void* object)
    {
        const Guard guard(lock_);
        ++static_cast<Mapping*>(object)->references;
    }

    void map_close(void* object)
    {
        auto* mapping = static_cast<Mapping*>(object);
        PageSets::Garbage garbage;
        bool current{};
        {
            const Guard guard(lock_);
            if (--mapping->references)
            {
                return;
            }
            garbage = sets_.put(*mapping->set);
            mapping->set = nullptr;
            unlink(mappings_, mapping);
            current = mapping->generation == generation_;
            if (current)
            {
                mapping->next = closed_;
                closed_ = mapping;
            }
        }
        discard(garbage);
        if (current)
        {
            host_.wake_worker();
        }
        else
        {
            host_.drop(mapping);
        }
    }

    // Whether a thread that sleeps on this place has something to do.
    [[nodiscard]] bool due(usize place)
    {
        const Guard guard(lock_);
        return place < LL_REQUESTS && (requests_[place].stage == Stage::done || requests_[place].job.posted);
    }

    // ---- The picture ------------------------------------------------------------

    struct Picture
    {
        PageSets::Set* set{};
        ll_screen screen{};
        u64 generation{};
    };

    // A reference to the buffer that the card shows. Null without one.
    [[nodiscard]] Picture hold_picture()
    {
        const Guard guard(lock_);
        if (!live_ || !picture_.set)
        {
            return {};
        }
        ++picture_.set->references;
        return picture_;
    }

    // The part of it that is new, and the end of the reference.
    void show(const Picture& picture, u32 x, u32 y, u32 width, u32 height)
    {
        PageSets::Garbage garbage;
        {
            const Guard guard(lock_);
            garbage = sets_.put(*picture.set);
            if (picture_.generation == picture.generation && picture_.screen.serial == picture.screen.serial && width
                && height)
            {
                damage_.add(x, y, x + width, y + height);
            }
        }
        discard(garbage);
        host_.wake_worker();
    }

    [[nodiscard]] bool has_picture()
    {
        const Guard guard(lock_);
        return live_ && picture_.set;
    }

    // How many pictures the card was told of.
    [[nodiscard]] u32 shown()
    {
        const Guard guard(lock_);
        return shown_;
    }

    // ---- The worker ---------------------------------------------------------------

    // Every domain of this boot gets a number of its own here, whoever started it.
    void begin(GraphicsRegion& region)
    {
        const Guard guard(lock_);
        generation_ = ++generations_;
        region_ = &region;
        last_ = 0;
    }

    // The driver is there and serves its files.
    void serve()
    {
        {
            const Guard guard(lock_);
            live_ = true;
        }
        host_.redraw();
    }

#if defined(OK_ENABLE_TEST_POINTS)
    bool fault_requested()
    {
        const Guard guard(lock_);
        return fault_requested_;
    }
#endif

    // Everybody who waits gets an error, and old files stay errors. Memory that programs still map lives on.
    void end()
    {
        Mapping* closed{};
        {
            const Guard guard(lock_);
            live_ = false;
#if defined(OK_ENABLE_TEST_POINTS)
            fault_requested_ = false;
#endif
            generation_ = 0;
            region_ = nullptr;
            damage_ = {};
            showing_ = false;
            for (auto& request : requests_)
            {
                if (request.stage == Stage::free)
                {
                    continue;
                }
                bury(request);
                if (request.caller && !request.deserted)
                {
                    request.result = -5; // EIO
                    request.job.posted = false;
                    request.stage = Stage::done;
                }
                else
                {
                    request = {};
                }
            }
            for (auto& file : files_)
            {
                file.known = file.asking = file.wanted = false;
                if (file.used && file.gone)
                {
                    file = {};
                }
            }
            closed = std::exchange(closed_, nullptr);
        }
        while (closed)
        {
            erase(std::exchange(closed, closed->next));
        }
        for (usize i = 0; i < LL_REQUESTS; ++i)
        {
            host_.wake_place(i);
        }
        for (auto& file : files_)
        {
            wake(file);
        }
    }

    // After the device is silent, or never will be.
    void retire(bool lost)
    {
        drop_picture();
        for (usize i = 0; i < PageSets::capacity; ++i)
        {
            PageSets::Garbage garbage;
            {
                const Guard guard(lock_);
                garbage = sets_.retire(i, lost);
            }
            discard(garbage);
        }
    }

    // The next thing that the domain should know.
    bool news(ll_message& event)
    {
        Mapping* closed{};
        bool found{};
        {
            const Guard guard(lock_);
            for (auto& request : requests_)
            {
                // The driver has taken these before it asked for more.
                if (request.stage == Stage::told)
                {
                    request = {};
                }
            }
            prepare(closed);
            for (usize n = 0; n < LL_REQUESTS && !found; ++n)
            {
                const usize i = turn_ = (turn_ + 1) % LL_REQUESTS;
                auto& request = requests_[i];
                if (request.stage == Stage::queued)
                {
                    event.operation = LL_REQUEST;
                    // Requests without an answer are over when the domain wants the next news.
                    request.stage = request.record.kind == LL_FILE_RELEASE || request.record.kind == LL_MAP_RELEASE
                                        ? Stage::told
                                        : Stage::sent;
                }
                else if (request.stage == Stage::sent && request.cancel)
                {
                    event.operation = LL_CANCEL;
                    request.cancel = false;
                }
                else
                {
                    continue;
                }
                event.offset = static_cast<ll_u32>(i);
                event.auxiliary = request.record.number;
                found = true;
            }
        }
        if (closed)
        {
            erase(closed);
        }
        if (found || closed)
        {
            // There may be more.
            host_.wake_worker();
        }
        return found;
    }

    [[nodiscard]] static constexpr bool takes(u32 operation)
    {
        return operation >= LL_REPLY && operation <= LL_SCREEN_NEW;
    }

    // One call of the domain. False for a broken protocol. View maps and unmaps sets for the driver.
    template <class View>
    bool call(ll_message& r, View& view)
    {
        {
            const Guard guard(lock_);
            if (r.offset != LL_NOBODY && (r.offset >= LL_REQUESTS || requests_[r.offset].stage != Stage::sent))
            {
                return false;
            }
        }
        const bool nobody = r.offset == LL_NOBODY;
        switch (r.operation)
        {
            case LL_REPLY:
                return !nobody && reply(r);
            case LL_COPY_IN:
            case LL_COPY_OUT:
                return !nobody && r.length && r.length <= LL_WINDOW && !(r.value >> (8 * sizeof(uptr) - 1)) && work(r);
            case LL_FD_RESERVE:
            case LL_FD_FIND:
            case LL_FD_CANCEL:
                return !nobody && work(r);
            case LL_FD_INSTALL:
                return !nobody && r.auxiliary && !(r.auxiliary >> 32) && install(r);
            case LL_FILE_WAKE:
                return woken(r.value);
            case LL_FILE_UNMAP:
                unmap(r.value, r.auxiliary);
                return true;
            case LL_PAGES_GET:
                return pages_get(r);
            case LL_PAGES_BUS:
                return pages_bus(r);
            case LL_PAGES_PUT:
                return pages_put(r);
            case LL_PAGES_MAP:
            case LL_PAGES_UNMAP:
                return pages_view(r, view);
            case LL_SCREEN_NEW:
                return screen();
            default:
                return false;
        }
    }

private:
    enum class Stage : u8
    {
        free,
        queued,
        sent,
        done,
        // Told without an answer to come. Free when the domain has come back.
        told
    };

    // What the kernel fills into a record.
    struct Wish
    {
        u64 argument{}, offset{}, length{};
        u32 kind{}, file{}, command{}, flags{};

        [[nodiscard]] ll_request_record record() const
        {
            ll_request_record r{};
            r.argument = argument;
            r.offset = offset;
            r.length = length;
            r.kind = kind;
            r.file = file;
            r.command = command;
            r.flags = flags;
            return r;
        }
    };

    // What only the calling thread can do.
    struct Job
    {
        ll_message message{};
        bool posted{}, running{}, finished{};
    };

    struct Request
    {
        Stage stage{};
        // The thread went away, or the kernel does not care for the answer.
        bool deserted{}, cancel{}, interrupted{}, caller{}, refused{};
        ModuleCall call{};
        ll_request_record record{};
        File* file{};
        // Its object is the request's until the caller takes the answer.
        Mapping* mapping{};
        i64 result{};
        Job job{};
    };

    struct Damage
    {
        u32 left{~0u}, top{~0u}, right{}, bottom{};

        void add(u32 l, u32 t, u32 r, u32 b)
        {
            left = l < left ? l : left;
            top = t < top ? t : top;
            right = r > right ? r : right;
            bottom = b > bottom ? b : bottom;
        }
    };

    File* claim(ModuleFile* file, const ModuleCall& call, u64 holder = 0)
    {
        const Guard guard(lock_);
        File* free{};
        usize taken{}, own{};
        for (auto& record : files_)
        {
            free = record.used ? free : &record;
            taken += record.used;
            own += record.used && record.user == call.uid;
        }
        if (!live_ || taken >= file_capacity - kernel_files || (call.uid && own >= user_files))
        {
            return nullptr;
        }
        *free = {.file = file, .generation = generation_, .user = call.uid, .holder = holder, .used = true};
        return free;
    }

    void stale(File& file)
    {
        const Guard guard(lock_);
        file.known = false;
        // An answer on its way may be older than the call that ended.
        file.wanted |= file.asking;
    }

    static bool same(const Request& request, const Wish& record, const ModuleCall& call)
    {
        return request.caller && !request.deserted && request.call.tid == call.tid && request.call.pid == call.pid
               && request.record.kind == record.kind && request.record.command == record.command
               && request.record.argument == record.argument && request.record.offset == record.offset
               && request.record.length == record.length;
    }

    // The request that this thread sleeps on, or a new one. LL_REQUESTS without a place.
    usize enter(const Wish& record, const ModuleCall& call, File* file, Mapping*& mapping, i64& error)
    {
        const Guard guard(lock_);
        usize free = LL_REQUESTS, taken{}, own{}, users{};
        for (usize i = 0; i < LL_REQUESTS; ++i)
        {
            auto& request = requests_[i];
            if (request.stage == Stage::free)
            {
                free = free == LL_REQUESTS ? i : free;
                continue;
            }
            ++taken;
            own += request.caller && request.call.pid == call.pid;
            users += request.caller && request.call.uid == call.uid;
            if (request.caller && request.call.tid == call.tid && request.call.pid == call.pid && !request.deserted)
            {
                if (file == request.file && same(request, record, call))
                {
                    return i;
                }
                // It came back with something else. Nobody will take the old answer.
                desert(request);
            }
        }
        if (!live_ || file->generation != generation_ || (!file->number && record.kind != LL_FILE_OPEN))
        {
            error = -19; // ENODEV
            return LL_REQUESTS;
        }
        if (taken >= LL_REQUESTS - kernel_places || own >= process_places || (call.uid && users >= user_places)
            || free == LL_REQUESTS)
        {
            error = 0;
            return LL_REQUESTS;
        }
        auto& request = requests_[free];
        request = {
            .stage = Stage::queued,
            .caller = true,
            .call = call,
            .record = record.record(),
            .file = file,
            .mapping = std::exchange(mapping, nullptr)
        };
        request.record.file = file->number;
        request.record.process = call.pid;
        request.record.flags |= call.euid ? 0u : u32{LL_ADMIN};
        host_.name(call, request.record.name);
        publish(free);
        return free;
    }

    // Writes the record where the domain reads it.
    void publish(usize place)
    {
        auto& request = requests_[place];
        request.record.number = ++last_;
        region_->requests[place] = request.record;
    }

    void desert(Request& request)
    {
        // The domain does not know of the one yet and has answered the other.
        if (request.stage == Stage::queued || request.stage == Stage::done)
        {
            bury(request);
            request = {};
            return;
        }
        request.deserted = true;
        request.cancel = true;
        request.job.posted = request.job.running;
    }

    // Nobody takes the mapping of this request. The domain hears of it if it has given it a number.
    void bury(Request& request)
    {
        if (auto* mapping = std::exchange(request.mapping, nullptr))
        {
            mapping->next = closed_;
            closed_ = mapping;
        }
    }

    void erase(Mapping* mapping)
    {
        PageSets::Garbage garbage;
        if (mapping->set)
        {
            const Guard guard(lock_);
            garbage = sets_.put(*mapping->set);
        }
        discard(garbage);
        host_.drop(mapping);
    }

    // Asks the domain and waits. A call that may sleep returns call_parks when that takes too long.
    i64 ask(const Wish& record, const ModuleCall& call, File* file, bool may_park = true)
    {
        Mapping* none{};
        return ask(record, call, file, may_park, none);
    }

    i64 ask(const Wish& record, const ModuleCall& call, File* file, bool may_park, Mapping*& mapping)
    {
        // Calls that cannot sleep give up after this many short waits.
        for (usize rounds = 0; rounds < 5000; ++rounds)
        {
            i64 error{};
            const usize place = enter(record, call, file, mapping, error);
            if (place == LL_REQUESTS)
            {
                if (error || may_park)
                {
                    return error ? error : call_parks - i64{LL_REQUESTS};
                }
                static_cast<void>(host_.await(place, [] { return false; }, false));
                continue;
            }
            if (auto* spare = std::exchange(mapping, nullptr))
            {
                // The call has come back to its request, which has an object already.
                host_.drop(spare);
            }
            host_.wake_worker();
            auto& request = requests_[place];
            for (; rounds < 5000; ++rounds)
            {
                const auto waited = host_.await(place, [&] { return due(place); }, may_park && !request.interrupted);
                if (serve(request, call))
                {
                    host_.wake_worker();
                    continue;
                }
                i64 result{};
                if (finish(request, call, mapping, result))
                {
                    return result;
                }
                if (waited == Wait::signal)
                {
                    const Guard guard(lock_);
                    if (owns(request, call))
                    {
                        request.interrupted = request.cancel = true;
                    }
                }
                host_.wake_worker();
                if (may_park)
                {
                    return call_parks - static_cast<i64>(place);
                }
            }
            const Guard guard(lock_);
            if (owns(request, call))
            {
                desert(request);
            }
            break;
        }
        return -5; // EIO
    }

    static bool owns(const Request& request, const ModuleCall& call)
    {
        return request.stage != Stage::free && request.caller && !request.deserted && request.call.tid == call.tid;
    }

    bool finish(Request& request, const ModuleCall& call, Mapping*& mapping, i64& result)
    {
        const Guard guard(lock_);
        if (!owns(request, call))
        {
            // The thread is exiting, and the worker noticed first.
            result = -4; // EINTR
            return true;
        }
        if (request.stage != Stage::done)
        {
            return false;
        }
        result = request.result;
        mapping = request.mapping;
        if (mapping && result > 0)
        {
            mapping->next = mappings_;
            mappings_ = mapping;
        }
        request = {};
        return true;
    }

    // Does what the domain asked of the calling thread.
    bool serve(Request& request, const ModuleCall& call)
    {
        ll_message message;
        u8* window{};
        u64 holder{};
        {
            const Guard guard(lock_);
            if (!request.job.posted || !owns(request, call))
            {
                return false;
            }
            message = request.job.message;
            window = region_->window;
            holder = request.record.number;
            request.job.running = true;
        }
        // The domain stands still meanwhile, so nobody else touches the window.
        switch (message.operation)
        {
            case LL_COPY_IN:
                message.status = host_.copy_in(call, window, message.value, message.length) ? LL_OK : LL_DENIED;
                break;
            case LL_COPY_OUT:
                message.status = host_.copy_out(call, message.value, window, message.length) ? LL_OK : LL_DENIED;
                break;
            case LL_FD_RESERVE:
                reserve(message, call, holder);
                break;
            case LL_FD_CANCEL:
                host_.cancel(call, static_cast<i32>(message.value));
                break;
            case LL_FD_FIND:
                find(message, call);
                break;
            default:
                break;
        }
        const Guard guard(lock_);
        request.job.message = message;
        request.job.posted = request.job.running = false;
        request.job.finished = true;
        return true;
    }

    void reserve(ll_message& message, const ModuleCall& call, u64 holder)
    {
        auto* record = claim(nullptr, call, holder);
        const i64 fd = record ? host_.reserve(call, record, message.flags, record->file) : -23;
        if (fd >= 0)
        {
            message.value = static_cast<u64>(fd);
            const Guard guard(lock_);
            // Another thread may have closed it already.
            if (record->holder == holder)
            {
                record->descriptor = message.value;
            }
            return;
        }
        if (record)
        {
            const Guard guard(lock_);
            *record = {};
        }
        message.status = LL_NO_MEMORY;
    }

    // Fills a descriptor that this request reserved. The worker does it alone, because the driver
    // cannot do anything about a failure.
    bool install(const ll_message& r)
    {
        const Guard guard(lock_);
        const auto number = static_cast<u32>(r.auxiliary);
        File* spare{};
        for (auto& file : files_)
        {
            if (!file.used)
            {
                spare = &file;
            }
            else if (
                !file.gone && !file.number && file.generation == generation_
                && file.holder == requests_[r.offset].record.number && file.descriptor == r.value
            )
            {
                file.number = number;
                file.holder = 0;
                file.file->flags = r.flags & open_flags;
                return true;
            }
        }
        // The program closed it or is gone. The file is over at once.
        if (spare)
        {
            *spare = {.generation = generation_, .number = number, .used = true, .gone = true};
        }
        return true;
    }

    void find(ll_message& message, const ModuleCall& call)
    {
        host_.with_file(
            call,
            static_cast<i32>(message.value),
            [&](void* found)
            {
                const auto* record = static_cast<const File*>(found);
                const Guard guard(lock_);
                if (record && record->generation == generation_ && record->number)
                {
                    message.auxiliary = record->number;
                }
                else
                {
                    message.status = LL_DENIED;
                }
            }
        );
    }

    // ---- Calls of the domain ----------------------------------------------------

    // Hands a job to the thread behind a request and waits for it. The domain stands still.
    bool work(ll_message& r)
    {
        auto& request = requests_[r.offset];
        bool posted{};
        {
            const Guard guard(lock_);
            if (request.caller && !request.deserted)
            {
                request.job = {.message = r, .posted = true};
                posted = true;
            }
        }
        for (usize rounds = 0; posted; ++rounds)
        {
            host_.wake_place(r.offset);
            host_.job(
                [&]
                {
                    const Guard guard(lock_);
                    return !request.job.posted;
                }
            );
            const bool there = host_.alive(request.call), stopped = host_.stopped(request.call);
            const Guard guard(lock_);
            if (request.job.finished)
            {
                r = request.job.message;
                return true;
            }
            if (request.job.running)
            {
                continue;
            }
            if (!there || request.deserted)
            {
                desert(request);
                break;
            }
            // A stopped program must not stop the picture. If its call fails for this, it ends with EINTR.
            if (stopped || rounds > job_rounds)
            {
                request.job.posted = false;
                request.refused = true;
                break;
            }
        }
        // The driver cannot do anything about a descriptor that stays. The exit of the program closes it.
        r.status = r.operation == LL_FD_CANCEL ? LL_OK : LL_DENIED;
        return true;
    }

    bool reply(const ll_message& r)
    {
        auto result = static_cast<i64>(r.value);
        File* told{};
        {
            const Guard guard(lock_);
            auto& request = requests_[r.offset];
            const auto kind = request.record.kind;
            if (kind == LL_FILE_POLL)
            {
                request.file->asking = false;
                request.file->ready = result < 0 ? u32{module_poll_err} : static_cast<u32>(result);
                // A change that came in the meantime needs another question.
                request.file->known = !request.file->wanted;
                // Nobody waits for the news that there is nothing.
                told = request.file->ready ? request.file : nullptr;
            }
            else if (kind == LL_SCREEN_SHOW)
            {
                showing_ = false;
                ++shown_;
            }
            else if (kind == LL_FILE_OPEN && result > 0)
            {
                if (result >> 32)
                {
                    return false;
                }
                request.file->number = static_cast<u32>(result);
            }
            else if (kind == LL_FILE_OPEN && request.deserted && request.file->gone)
            {
                // Its open() is over. One that is not cleans up by itself.
                *request.file = {};
            }
            else if (kind == LL_FILE_MAP && result > 0 && !accept(r, request, result))
            {
                return false;
            }
            if (request.caller && !request.deserted)
            {
                request.result = request.refused && result < 0 ? -4 : result;
                request.stage = Stage::done;
            }
            else
            {
                bury(request);
                request = {};
            }
        }
        host_.wake_place(r.offset);
        // A release or the rest of the picture may have waited for this.
        host_.wake_worker();
        if (told)
        {
            wake(*told);
        }
        return true;
    }

    // Fills the mapping of a program from the answer. Memory of the card itself cannot be mapped yet.
    bool accept(const ll_message& r, Request& request, i64& result)
    {
        auto& mapping = *request.mapping;
        auto* set = r.flags & LL_MAP_SET ? sets_.find(r.auxiliary >> 32) : nullptr;
        const u64 first = r.auxiliary & 0xffffffff;
        if (r.value >> 31
            || (r.flags & LL_MAP_SET && (!set || first >= set->pages || mapping.pages > set->pages - first)))
        {
            return false;
        }
        mapping.number = static_cast<u32>(r.value);
        mapping.generation = generation_;
        if (!set)
        {
            // The caller is told so, and the domain forgets it.
            bury(request);
            result = -19; // ENODEV
            return true;
        }
        ++set->references;
        mapping.set = set;
        mapping.first = static_cast<u32>(first);
        mapping.memory = r.flags;
        return true;
    }

    bool woken(u64 number)
    {
        {
            const Guard guard(lock_);
            for (auto& file : files_)
            {
                if (file.used && !file.gone && file.number == number && file.generation == generation_)
                {
                    file.known = false;
                    file.wanted = true;
                }
            }
        }
        // The question goes out when the domain wants the next news.
        host_.wake_worker();
        return true;
    }

    static bool covers(const Mapping& mapping, u64 offset, u64 bytes)
    {
        return mapping.offset < offset + bytes && offset < mapping.offset + u64{mapping.pages} * LL_PAGE;
    }

    void unmap(u64 offset, u64 bytes)
    {
        for (;;)
        {
            Mapping* found{};
            {
                const Guard guard(lock_);
                for (auto* mapping = mappings_; mapping && !found; mapping = mapping->next)
                {
                    if (!mapping->dead && mapping->generation == generation_ && covers(*mapping, offset, bytes))
                    {
                        mapping->dead = true;
                        ++mapping->references;
                        found = mapping;
                    }
                }
                for (auto& request : requests_)
                {
                    // Answered, and not taken by its program yet.
                    if (auto* mapping = request.mapping; mapping && mapping->set && covers(*mapping, offset, bytes))
                    {
                        mapping->dead = true;
                    }
                }
            }
            if (!found)
            {
                return;
            }
            host_.zap(found);
            map_close(found);
        }
    }

    bool pages_get(ll_message& r)
    {
        const usize pages = r.length;
        u32 user = 0;
        bool room{};
        {
            const Guard guard(lock_);
            user = r.offset == LL_NOBODY ? 0 : requests_[r.offset].call.uid;
            room = sets_.admits(user, pages);
        }
        auto* lists = room ? sets_.create(pages) : nullptr;
        if (lists)
        {
            const Guard guard(lock_);
            r.value = sets_.add(lists, pages, user);
        }
        if (!lists || !r.value)
        {
            if (lists)
            {
                sets_.destroy(lists, pages);
            }
            r.value = 0;
            r.status = LL_NO_MEMORY;
        }
        return true;
    }

    bool pages_bus(ll_message& r)
    {
        const Guard guard(lock_);
        const auto* set = sets_.find(r.value);
        if (!set || !r.length || r.length > LL_WINDOW / 8 || r.auxiliary >= set->pages
            || r.length > set->pages - r.auxiliary)
        {
            return false;
        }
        for (u32 i = 0; i < r.length; ++i)
        {
            const u64 bus = PageSets::at(*set, static_cast<usize>(r.auxiliary) + i) - arch::ram_base;
            __builtin_memcpy(region_->window + 8 * i, &bus, sizeof(bus));
        }
        return true;
    }

    bool pages_put(const ll_message& r)
    {
        PageSets::Garbage garbage;
        {
            const Guard guard(lock_);
            auto* set = sets_.find(r.value);
            if (!set || set->view)
            {
                return false;
            }
            set->owned = false;
            garbage = sets_.put(*set);
        }
        discard(garbage);
        return true;
    }

    template <class View>
    bool pages_view(ll_message& r, View& view)
    {
        PageSets::Set* set{};
        {
            const Guard guard(lock_);
            set = sets_.find(r.value);
        }
        // Only the domain's own calls change a view, and they come one after another.
        if (!set || !set->view != (r.operation == LL_PAGES_MAP) || r.flags > LL_DEVICE)
        {
            return false;
        }
        if (r.operation == LL_PAGES_UNMAP)
        {
            view.close(set->view, set->pages);
            set->view = 0;
            return true;
        }
        set->view = view.open(*set);
        r.value = set->view;
        r.status = set->view ? LL_OK : LL_NO_MEMORY;
        return true;
    }

    bool screen()
    {
        PageSets::Garbage garbage;
        {
            const Guard guard(lock_);
            const ll_screen screen = region_->screen;
            auto* set = screen.serial ? sets_.find(screen.set) : nullptr;
            if (screen.serial
                && (!set || !screen.width || !screen.height || screen.width > 16384 || screen.height > 16384
                    || screen.pitch < screen.width * 4 || screen.pitch > 1u << 17 || (screen.pitch & 3)
                    || u64{screen.pitch} * screen.height > u64{set->pages} * LL_PAGE))
            {
                return false;
            }
            auto* old = picture_.set;
            picture_ = {};
            damage_ = {};
            if (set)
            {
                ++set->references;
                picture_ = {set, screen, generation_};
                damage_.add(0, 0, screen.width, screen.height);
            }
            if (old)
            {
                garbage = sets_.put(*old);
            }
        }
        discard(garbage);
        host_.redraw();
        return true;
    }

    void drop_picture()
    {
        PageSets::Garbage garbage;
        {
            const Guard guard(lock_);
            if (picture_.set)
            {
                garbage = sets_.put(*picture_.set);
            }
            picture_ = {};
            damage_ = {};
        }
        discard(garbage);
    }

    // Turns what the kernel owes the domain into requests, as long as there are places.
    void prepare(Mapping*& closed)
    {
        usize free = LL_REQUESTS;
        for (usize i = 0; i < LL_REQUESTS; ++i)
        {
            auto& request = requests_[i];
            if (request.stage != Stage::free && request.caller && !request.deserted && !host_.alive(request.call))
            {
                desert(request);
            }
            free = request.stage == Stage::free ? i : free;
        }
        if (free == LL_REQUESTS || !live_)
        {
            return;
        }
        auto& request = requests_[free];
        const auto put = [&](const Wish& record, File* file)
        {
            request = {.stage = Stage::queued, .record = record.record(), .file = file};
            __builtin_memcpy(request.record.name, "kernel", 7);
            publish(free);
        };
        if (closed_)
        {
            closed = std::exchange(closed_, closed_->next);
            if (closed->number)
            {
                put({.kind = LL_MAP_RELEASE, .command = closed->number}, nullptr);
            }
            return;
        }
        if (!showing_ && picture_.set && damage_.right > damage_.left)
        {
            showing_ = true;
            const u64 width = damage_.right - damage_.left, height = damage_.bottom - damage_.top;
            put({.offset = damage_.left | u64{damage_.top} << 32,
                 .length = width | height << 32,
                 .kind = LL_SCREEN_SHOW,
                 .flags = LL_ADMIN},
                nullptr);
            damage_ = {};
            return;
        }
        for (auto& file : files_)
        {
            if (!file.used || file.generation != generation_ || !file.number)
            {
                continue;
            }
            if (file.gone && !busy(file))
            {
                put({.length = 1, .kind = LL_FILE_RELEASE, .file = file.number}, nullptr);
                file = {};
                return;
            }
            if (!file.gone && file.wanted && !file.asking)
            {
                file.wanted = false;
                file.asking = true;
                put({.kind = LL_FILE_POLL,
                     .file = file.number,
                     .command = module_poll_in | module_poll_out | module_poll_pri},
                    &file);
                return;
            }
        }
    }

    // A request that still names this record or its number.
    [[nodiscard]] bool busy(const File& file) const
    {
        for (const auto& request : requests_)
        {
            if (request.stage != Stage::free && request.stage != Stage::told
                && (request.file == &file || (request.file && request.record.file == file.number)))
            {
                return true;
            }
        }
        return false;
    }

    void wake(const File& file)
    {
        ModuleFile* target{};
        {
            const Guard guard(lock_);
            target = file.used && !file.gone ? file.file : nullptr;
        }
        if (target)
        {
            host_.wake_file(target);
        }
    }

    void discard(const PageSets::Garbage& garbage)
    {
        if (garbage.lists)
        {
            sets_.destroy(garbage.lists, garbage.pages);
        }
    }

    static void unlink(Mapping*& head, const Mapping* mapping)
    {
        for (auto** link = &head; *link; link = &(*link)->next)
        {
            if (*link == mapping)
            {
                *link = mapping->next;
                return;
            }
        }
    }

    Host& host_;
    typename Host::Lock lock_{};
    PageSets sets_{};
    std::array<Request, LL_REQUESTS> requests_{};
    std::array<File, file_capacity> files_{};
    // Mapped by programs, and closed by them but still known to the domain.
    Mapping* mappings_{};
    Mapping* closed_{};
    Picture picture_{};
#if defined(OK_ENABLE_TEST_POINTS)
    bool fault_requested_{};
#endif
    Damage damage_{};
    GraphicsRegion* region_{};
    u64 generation_{}, generations_{}, last_{};
    usize turn_{};
    u32 shown_{};
    bool live_{}, showing_{};
};

// A graphics card. Its driver serves the files of the service and shows the native picture.
template <class Board, class Service>
class GraphicsFunction final : public FunctionSession<GraphicsFunction<Board, Service>, Board, GraphicsStorage>
{
    using Base = FunctionSession<GraphicsFunction<Board, Service>, Board, GraphicsStorage>;
    using Shared = typename Base::Base;
    friend Shared;
    friend Base;
    using Base::board_;
    using Base::id_;
    using Base::park;
    using Base::s_;
    static constexpr u16 minor = LL_GRAPHICS_MINOR;

public:
    GraphicsFunction(Supervisor& owner, GraphicsStorage& storage, Board& board, Service& service)
        : Base(owner, storage, board)
        , service_(service)
    {
    }

    Status start(Bytes file, const Policy& policy, const PciPackage& package, u32 target)
    {
        auto status = Base::start(file, policy, package, target);
        if (status)
        {
            service_.begin(s_.region);
        }
        return status;
    }

    [[nodiscard]] const ll_graphics& region() const
    {
        return s_.region;
    }

    [[nodiscard]] Service& service() const
    {
        return service_;
    }

    // After the end, when nothing runs in the domain any more.
    void retire()
    {
        const auto end = this->end();
        service_.retire(end == End::unsafe || end == End::quarantined || this->lingering());
        while (tables_ && end != End::unsafe)
        {
            service_.sets().drop(tables_memory_[--tables_]);
        }
    }

    // The buffers that the driver asked to see.
    uptr open(const PageSets::Set& set)
    {
        auto* piece = views_.take(set.pages);
        if (!piece)
        {
            return 0;
        }
        const uptr address = piece->address;
        auto& window = board_.views();
        bool complete = true;
        for (usize i = window.spares(), all = window.missing(address, set.pages); i < all && complete; ++i)
        {
            const uptr table = tables_ < tables_memory_.size() ? service_.sets().page() : 0;
            complete = table != 0;
            if (complete)
            {
                tables_memory_[tables_++] = table;
                window.add(*reinterpret_cast<Table*>(table));
            }
        }
        for (usize i = 0; i < set.pages && complete; ++i)
        {
            // The caches are shared with the device, so every kind of memory is mapped alike.
            complete = window.map(address + i * LL_PAGE, PageSets::at(set, i) - arch::ram_base, 1, Access::data);
        }
        if (!complete)
        {
            close(address, set.pages);
            return 0;
        }
        return address;
    }

    void close(uptr address, usize pages)
    {
        board_.views().unmap(address, pages);
        *views_.find(address) = {};
    }

private:
    [[nodiscard]] static constexpr bool broken()
    {
        return false;
    }

    [[nodiscard]] bool news(ll_message& event)
    {
        return service_.news(event);
    }

    [[nodiscard]] static constexpr bool takes(u32 operation)
    {
        return Service::takes(operation);
    }

    void close()
    {
        service_.end();
    }

    bool dispatch(ll_message& r)
    {
        if (r.handle != this->token(1))
        {
            return false;
        }
        if (takes(r.operation))
        {
            if (r.operation == LL_COPY_IN || r.operation == LL_COPY_OUT)
            {
                // The program decides how many of these there are, and the CPU is free during each.
                this->uncounted();
            }
            return service_.call(r, *this);
        }
        if (r.operation != LL_WAIT)
        {
            return this->control(r);
        }
        if (!service_.attached() && s_.region.generation == id_)
        {
            service_.serve();
        }
        return !r.offset && !r.length && !r.flags && !r.value && park();
    }

    Service& service_;
    Addresses<256> views_{LL_VIEW_BASE, (usize{1} << 30) / LL_PAGE};
    std::array<uptr, 512> tables_memory_{};
    usize tables_{};
};
} // namespace ok::domain
