#include "../../src/fs/inotify.hpp"
#include "ext4_realtime_model.hpp"
#include "ok/abi/linux_user.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/fs/fat_fs.hpp"
#include "ok/posix/posix.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

using namespace ok;
namespace n = fs::notify;
namespace lu = abi::linux_user;

void instance(const lu::ProfileData& profile)
{
    const auto handle = n::create(nullptr, {}, 5, profile.big_endian).value();
    auto park = [](u64) { return Status::success(); };
    auto fail = [](const std::byte*, usize) { return false; };
    assert(n::read(handle, 64, park, fail).status().code() == StatusCode::would_block);
    {
        n::Batch first;
        {
            const n::Lock::Guard hold(n::lock);
            first.stage(*n::lookup(handle), {17, 0x40, 0x11223344, "abcdefghijklmnop"});
        }
        {
            n::Batch second;
            const n::Lock::Guard hold(n::lock);
            second.stage(*n::lookup(handle), {18, 4});
        }
        assert(!n::available(handle));
    }
    assert(n::available(handle) == 64);
    assert(n::read(handle, 47, park, fail).status().code() == StatusCode::invalid_argument);
    assert(n::read(handle, 64, park, fail).status().code() == StatusCode::fault);
    assert(n::available(handle) == 64);
    auto read = n::read(
        handle,
        63,
        park,
        [&](const std::byte* bytes, usize size)
        {
            assert(size == 48);
            const bool big = profile.big_endian;
            assert(bytes[big ? 3 : 0] == std::byte{17} && bytes[big ? 7 : 4] == std::byte{0x40});
            assert(bytes[8] == (big ? std::byte{0x11} : std::byte{0x44}));
            assert(bytes[big ? 15 : 12] == std::byte{32});
            assert(!std::memcmp(bytes + 16, "abcdefghijklmnop", 16));
            for (usize i = 32; i < size; ++i)
            {
                assert(bytes[i] == std::byte{});
            }
            assert(n::read(handle, 64, park, fail).status().code() == StatusCode::would_block);
            return true;
        }
    );
    assert(read && read.value() == 48 && n::available(handle) == 16);
    assert(
        n::read(
            handle,
            64,
            park,
            [](const std::byte* bytes, usize size)
            {
                assert(size == 16 && bytes[12] == std::byte{} && bytes[15] == std::byte{});
                return true;
            }
        ).value()
        == 16
    );
    n::release(handle);
    assert(n::read(handle, 64, park, fail).status().code() == StatusCode::bad_descriptor);
}

void marks(const lu::ProfileData& profile)
{
    const auto h = n::create(nullptr, {}, 33, profile.big_endian).value();
    const n::Key key{&profile, 3};
    auto add = [&](u32 mask) { return n::add(h, key, &profile, 1, mask, n::detach_sequence); };
    auto emit = [&](u32 bits, bool detached = false)
    {
        n::Batch batch;
        const n::Lock::Guard hold(n::lock);
        batch.emit(key, bits, {}, 0, detached);
    };
    auto drain = [&](std::initializer_list<u32> masks)
    {
        auto next = masks.begin();
        auto size = n::read(
            h,
            4096,
            [](u64) { return Status::success(); },
            [&](const std::byte* data, usize length)
            {
                assert(next != masks.end() && length == 16);
                u32 bits = 0;
                for (usize i = 0; i < 4; ++i)
                {
                    bits |= std::to_integer<u32>(data[4 + i]) << (8 * (profile.big_endian ? 3 - i : i));
                }
                assert(bits == *next++);
                return true;
            }
        );
        assert(size && size.value() == 16 * masks.size() && next == masks.end());
    };
    assert(!add(n::mask_add) && !add(n::mask_create | n::mask_add | 1) && !add(0x10001));
    auto wd = add(n::access).value();
    assert(add(n::mask_create | n::access).status().code() == StatusCode::already_exists);
    assert(add(n::modify | n::mask_add).value() == wd);
    emit(n::modify);
    emit(n::access);
    drain({n::modify, n::access});
    assert(add(n::modify | n::excl_unlink | n::oneshot).value() == wd);
    emit(n::access);
    emit(n::modify, true);
    assert(!n::available(h));
    emit(n::modify);
    assert(!n::Batch{}.remove(h, wd));
    drain({n::modify, n::ignored});
    auto next = add(n::access).value();
    assert(next != wd);
    emit(n::access);
    auto removed = n::read(
        h,
        16,
        [](u64) { return Status::success(); },
        [&](const std::byte*, usize)
        {
            assert(n::Batch{}.remove(h, next));
            return false;
        }
    );
    assert(!removed);
    drain({n::access, n::ignored});
    assert(add(n::delete_self));
    emit(n::delete_self);
    drain({n::delete_self, n::ignored});
    assert(add(n::access));
    n::Batch{}.detach(&profile, 2);
    assert(!n::available(h));
    n::Batch{}.detach(&profile, 1);
    drain({n::unmount, n::ignored});
    n::release(h);
    assert(n::watches.load() == 0);
}

void quota()
{
    auto h = n::create(nullptr, {}, 1, false).value();
    auto second = n::create(nullptr, {}, 1, false).value();
    for (usize i = 0; i < n::max_watches; ++i)
    {
        assert(n::add(h, {&h, i}, &h, 0, 1, n::detach_sequence));
    }
    assert(n::add(second, {&h, 0}, &h, 0, 1, n::detach_sequence).status().code() == StatusCode::no_space);
    assert(n::Batch{}.remove(h, 1));
    assert(n::add(second, {&h, 0}, &h, 0, 1, n::detach_sequence));
    n::release(h);
    n::release(second);
    assert(!n::watches.load());
}

class Disk final : public driver::BlockDevice
{
public:
    explicit Disk(const char* path)
        : file(std::fopen(path, "r+b"))
    {
        assert(file && !std::fseek(file, 0, SEEK_END));
        sectors = static_cast<u64>(std::ftell(file)) / 512;
    }

    ~Disk()
    {
        std::fclose(file);
    }

    driver::BlockGeometry geometry() const override
    {
        return {sectors, 512, true};
    }

    Status read_blocks(u64 sector, std::span<std::byte> bytes) override
    {
        assert(!std::fseek(file, sector * 512, SEEK_SET));
        assert(std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size());
        return {};
    }

    Status write_blocks(u64 sector, std::span<const std::byte> bytes) override
    {
        if (reject)
        {
            return Status::io_error();
        }
        assert(!std::fseek(file, sector * 512, SEEK_SET));
        assert(std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
        return {};
    }

    Status flush() override
    {
        ++flushes;
        return {};
    }

    usize flushes{};
    bool reject{};
    std::FILE* file;
    u64 sectors{};
};

struct Files
{
    fs::Ext4FileSystem ext4;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService files;

    explicit Files(Disk* disk)
    {
        testing::ext4_clock::set({{1700000000, 0}, {1, 1}, 1, time::RealtimeOrigin::administrator_software});
        if (disk)
        {
            assert(
                ext4.mount(*disk, {.timestamps = fs::Ext4TimestampPolicy::maintained, .batch_operations = 1})
                && vfs.mount("/", *ext4.root())
            );
        }
        assert(console.start() && files.initialize(vfs, console, scheduler));
        auto pid = scheduler.create_user_process(
            "notify",
            arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
        );
        assert(pid && files.activate(pid.value()) && files.set_identity(0, 0));
    }

    i32 watch(n::Handle h, std::string_view path, u32 mask)
    {
        auto held = files.resolve_node(posix::at_FDCWD, path);
        assert(held);
        auto* node = held.value().node();
        auto info = node->query_metadata();
        assert(info);
        auto result =
            n::add(h, n::identify(*node, info.value()), &vfs, held.value().handle().mount_id, mask, n::detach_sequence);
        assert(result);
        return result.value();
    }
};

struct Stream
{
    n::Handle h;
    bool big;

    explicit Stream(const lu::ProfileData& p)
        : h(n::create(nullptr, {}, 0, p.big_endian).value())
        , big(p.big_endian)
    {
    }

    ~Stream()
    {
        assert(!n::available(h));
        n::release(h);
    }

    u32 expect(i32 wd, u32 mask, std::string_view name = {})
    {
        u32 cookie{};
        auto record = n::read(
            h,
            16 + ((name.size() + 16) & ~usize{15}) * (name.size() != 0),
            [](u64) { return Status::success(); },
            [&](const std::byte* data, usize size)
            {
                auto word = [&](usize off)
                {
                    u32 result = 0;
                    for (usize i = 0; i < 4; ++i)
                    {
                        result |= std::to_integer<u32>(data[off + i]) << (8 * (big ? 3 - i : i));
                    }
                    return result;
                };
                if (static_cast<i32>(word(0)) != wd || word(4) != mask)
                {
                    std::fprintf(stderr, "got %d/%x expected %d/%x\n", word(0), word(4), wd, mask);
                }
                assert(static_cast<i32>(word(0)) == wd && word(4) == mask && word(12) == size - 16);
                assert(name.empty() ? size == 16 : name == reinterpret_cast<const char*>(data + 16));
                cookie = word(8);
                return true;
            }
        );
        assert(record);
        return cookie;
    }
};

void loss(const lu::ProfileData& profile)
{
    Stream s(profile);
    auto stage = [&](n::Event event)
    {
        n::Batch batch;
        const n::Lock::Guard hold(n::lock);
        batch.stage(*n::lookup(s.h), event);
    };
    for (int cycle = 0; cycle < 2; ++cycle)
    {
        for (usize i = 0; i < n::max_events + 12; ++i)
        {
            stage({3, n::moved_from, static_cast<u32>(i + 1), "a"});
            stage({3, n::moved_from, static_cast<u32>(i + 1), "a"});
        }
        assert(n::available(s.h) == n::max_events * 32 + 16);
        for (usize i = 0; i < n::max_events; ++i)
        {
            assert(s.expect(3, n::moved_from, "a") == i + 1);
        }
        s.expect(-1, n::overflow);
    }
    stage({3, n::created, 0, "a"});
    stage({3, n::created, 0, "b"});
    s.expect(3, n::created, "a");
    s.expect(3, n::created, "b");
    stage({1, n::modify});
    assert(
        n::read(
            s.h,
            16,
            [](u64) { return Status::success(); },
            [&](const std::byte*, usize)
            {
                stage({1, n::modify});
                return true;
            }
        ).value()
        == 16
    );
    s.expect(1, n::modify);
}

void changes(Files& fixture, const lu::ProfileData& profile)
{
    auto& files = fixture.files;
    assert(files.mkdir("/from") && files.mkdir("/to"));
    Stream s(profile);
    constexpr u32 names = n::created | n::deleted | n::moved_from | n::moved_to;
    const auto a = fixture.watch(s.h, "/from", names), b = fixture.watch(s.h, "/to", names);
    assert(files.mkdir("/from/sub"));
    assert(!files.mkdir("/from/sub"));
    s.expect(a, n::created | n::isdir, "sub");
    assert(files.rmdir("/from/sub"));
    s.expect(a, n::deleted | n::isdir, "sub");
    auto old = files.open("/to/file", posix::o_CREAT | posix::o_RDWR);
    auto temp = files.open("/from/tmp", posix::o_CREAT | posix::o_RDWR);
    assert(old && temp);
    s.expect(b, n::created, "file");
    s.expect(a, n::created, "tmp");
    const auto victim = fixture.watch(s.h, "/to/file", n::attrib | n::delete_self);
    const auto moved = fixture.watch(s.h, "/from/tmp", n::move_self | n::delete_self | n::attrib);
    assert(!files.rename("/from/missing", "/to/file"));
    assert(!files.renameat(posix::at_FDCWD, "/from/tmp", posix::at_FDCWD, "/to/file", 1));
    assert(!n::available(s.h));
    assert(files.rename("/from/tmp", "/to/file"));
    auto cookie = s.expect(a, n::moved_from, "tmp");
    assert(cookie && cookie == s.expect(b, n::moved_to, "file"));
    s.expect(victim, n::attrib);
    s.expect(moved, n::move_self);
    assert(!n::available(s.h) && files.close(old.value()));
    s.expect(victim, n::delete_self);
    s.expect(victim, n::ignored);
    assert(files.link("/to/file", "/to/alias"));
    s.expect(moved, n::attrib);
    s.expect(b, n::created, "alias");
    assert(fixture.watch(s.h, "/to/alias", n::delete_self | n::attrib) == moved);
    assert(files.rename("/to/file", "/to/alias") && !n::available(s.h));
    assert(files.unlink("/to/file"));
    s.expect(moved, n::attrib);
    s.expect(b, n::deleted, "file");
    assert(files.close(temp.value()));
    assert(files.unlink("/to/alias"));
    s.expect(moved, n::attrib);
    s.expect(b, n::deleted, "alias");
    s.expect(moved, n::delete_self);
    s.expect(moved, n::ignored);
    assert(files.rmdir("/from") && files.rmdir("/to"));
    s.expect(a, n::ignored);
    s.expect(b, n::ignored);
}

void handles(Files& fixture, const lu::ProfileData& profile)
{
    auto& files = fixture.files;
    assert(files.mkdir("/dir"));
    Stream s(profile);
    const auto dir =
        fixture.watch(s.h, "/dir", n::opened | n::access | n::modify | n::attrib | n::close_write | n::close_nowrite);
    const auto f = files.open("/dir/test", posix::o_RDWR | posix::o_CREAT).value();
    s.expect(dir, n::opened, "test");
    const auto file =
        fixture.watch(s.h, "/dir/test", n::access | n::modify | n::attrib | n::close_write | n::delete_self);
    std::byte byte{};
    assert(files.read(f, {&byte, 1}).value() == 0);
    assert(files.write(f, {&byte, 1}).value() == 1);
    s.expect(dir, n::modify, "test");
    s.expect(file, n::modify);
    assert(files.pread(f, {&byte, 1}, 0).value() == 1);
    s.expect(dir, n::access, "test");
    s.expect(file, n::access);
    assert(files.chmod("/dir/test", 0600));
    s.expect(dir, n::attrib, "test");
    s.expect(file, n::attrib);
    assert(files.change_mode_fd(f, 0644).ok());
    s.expect(dir, n::attrib, "test");
    s.expect(file, n::attrib);
    const fs::TimestampChange stamp{fs::TimestampChange::Kind::value, 1700000100, 300};
    assert(files.utimensat(posix::at_FDCWD, "/dir/test", stamp, stamp, 0));
    s.expect(dir, n::attrib, "test");
    s.expect(file, n::attrib);
    assert(files.truncate("/dir/test", 0));
    s.expect(dir, n::modify, "test");
    s.expect(file, n::modify);
    auto dup = files.duplicate(f).value();
    assert(files.close(f) && !n::available(s.h));
    assert(files.link("/dir/test", "/dir/second"));
    s.expect(file, n::attrib);
    auto r = files.open("/dir/second", posix::o_RDONLY).value();
    s.expect(dir, n::opened, "second");
    assert(files.rename("/dir/test", "/dir/doc"));
    assert(files.close(r));
    s.expect(dir, n::close_nowrite, "second");
    assert(files.unlink("/dir/second"));
    s.expect(file, n::attrib);
    assert(files.unlink("/dir/doc"));
    s.expect(file, n::attrib);
    assert(files.pwrite(dup, {&byte, 1}, 0).value() == 1);
    s.expect(dir, n::modify, "doc");
    s.expect(file, n::modify);
    assert(fixture.watch(s.h, "/dir", n::events | n::excl_unlink) == dir);
    assert(files.close(dup));
    s.expect(file, n::close_write);
    s.expect(file, n::delete_self);
    s.expect(file, n::ignored);
    assert(n::Batch{}.remove(s.h, dir));
    s.expect(dir, n::ignored);
    assert(files.rmdir("/dir"));
}

void sharing(Files& fixture, const lu::ProfileData& profile)
{
    auto& files = fixture.files;
    auto& scheduler = fixture.scheduler;
    const auto pid = files.getpid();
    auto* parent = scheduler.find(pid);
    const auto h = n::create(nullptr, {}, 0, profile.big_endian).value();
    const auto fd = files.install_desktop(h, true, true).value();
    const auto alias = files.duplicate(fd).value();
    const auto target = parent->fd_table().entry(fd)->description;
    const auto child = files.fork(pid).value();
    assert(scheduler.find(child)->fd_table().entry(alias)->description == target);
    assert(files.close(fd));
    const auto epoll = scheduler.create_desktop_object(sched::DesktopKind::epoll).value();
    const auto epfd = files.install_desktop(epoll, false, false).value();
    const auto id = parent->fd_table().entry(epfd)->description;
    assert(scheduler.epoll_control(id, 1, target, alias, 1, 42));
    const auto wd = fixture.watch(h, "/", n::created);
    assert(files.close(alias) && !n::available(h));
    assert(files.mkdir("/shared"));
    std::array<sched::EpollEntry, 1> snapshot;
    assert(scheduler.epoll_registrations(id, snapshot).value() == 1);
    assert(snapshot[0].data == 42 && snapshot[0].description == target);
    assert(n::available(scheduler.open_description(target)->desktop) == 32);
    assert(
        n::read(
            h,
            32,
            [](u64) { return Status::success(); },
            [&](const std::byte* bytes, usize)
            {
                return bytes[profile.big_endian ? 3 : 0] == std::byte(wd)
                       && !std::strcmp(reinterpret_cast<const char*>(bytes + 16), "shared");
            }
        ).value()
        == 32
    );
    assert(files.exit(child, 0) && files.wait(pid, child).value() == 0);
    assert(!n::lookup(h) && !scheduler.epoll_registrations(id, snapshot).value());
    assert(files.close(epfd) && files.rmdir("/shared"));
}

void cold(Files& fixture, bool unrelated)
{
    auto& files = fixture.files;
    auto f = files.open("/cold", posix::o_RDWR | posix::o_CREAT).value();
    assert(files.close(f));
    Stream watcher(lu::profiles[0]);
    if (unrelated)
    {
        assert(files.mkdir("/other"));
        fixture.watch(watcher.h, "/other", n::opened | n::modify | n::close_write | n::access);
    }
    fs::path_metrics = {};
    std::byte byte{};
    for (usize i = 0; i < 32; ++i)
    {
        f = files.open("/cold", posix::o_RDWR).value();
        assert(files.write(f, {&byte, 1}).value() == 1);
        assert(files.pread(f, {&byte, 1}, 0).value() == 1);
        assert(files.close(f));
    }
    const auto m = fs::path_metrics;
    std::printf(
        "%s, 32 open/write/read/close cycles: %u interest checks, %u notification locks, %u notification pages\n",
        unrelated ? "unrelated watch" : "no watches",
        m.notify_checks,
        m.notify_locks,
        m.notify_pages
    );
    // An open looks twice, for its name and for its event.
    assert(m.notify_checks == 160 && !m.notify_locks && !m.notify_pages);
    assert(files.unlink("/cold"));
    if (unrelated)
    {
        assert(files.rmdir("/other"));
        watcher.expect(1, n::ignored);
    }
}

constexpr u32 at_empty = 0x1000;

// What a caller that never comes back does with a parked open.
void cancel(Files& fixture, posix::PosixService::Truncation& pending)
{
    auto& scheduler = fixture.scheduler;
    scheduler.cancel_descriptor_slot(scheduler.find(fixture.files.getpid())->resources(), pending.slot);
    assert(scheduler.release_description(pending.description));
    pending = {};
}

void parked(Files& fixture, const lu::ProfileData& profile, bool fifo)
{
    auto& files = fixture.files;
    using Pending = posix::PosixService::Truncation;
    constexpr u32 write = posix::o_WRONLY | posix::o_TRUNC;
    assert(files.mkdir("/park"));
    assert(files.close(files.open("/park/f", posix::o_CREAT | posix::o_RDWR).value()));
    Stream s(profile);
    const auto dir = fixture.watch(s.h, "/park", n::events);
    const auto park = [&](std::string_view path, u32 flags)
    {
        Pending pending{};
        const auto opened = files.openat_limited(posix::at_FDCWD, path, flags, 0, ~u64{0}, &pending);
        assert(opened.status().code() == StatusCode::would_block && pending.slot && !n::available(s.h));
        return pending;
    };
    const auto moved = [&](std::string_view from, std::string_view to)
    {
        s.expect(dir, n::moved_from, from);
        s.expect(dir, n::moved_to, to);
    };

    auto pending = park("/park/f", write);
    assert(files.rename("/park/f", "/park/g"));
    moved("f", "g");
    auto fd = files.finish_truncate(pending, 0);
    assert(fd && files.close(fd.value()));
    s.expect(dir, n::modify, "g");
    s.expect(dir, n::opened, "g");
    assert(!n::available(s.h) && fixture.scheduler.release_description(pending.description));
    s.expect(dir, n::close_write, "g");

    // Never opened: a cancelled open has no close to report.
    pending = park("/park/g", write);
    cancel(fixture, pending);
    assert(!n::available(s.h));
    assert(files.rename("/park/g", "/park/f"));
    moved("g", "f");

    // A path truncation has no descriptor, only its name.
    Pending path{};
    assert(files.truncate("/park/f", 0, &path).code() == StatusCode::would_block && !n::available(s.h));
    assert(files.rename("/park/f", "/park/h"));
    moved("f", "h");
    assert(files.finish_truncate(path, 0));
    s.expect(dir, n::modify, "h");

    if (fifo)
    {
        assert(files.mkfifoat(posix::at_FDCWD, "/park/pipe", 0600));
        s.expect(dir, n::created, "pipe");
        pending = park("/park/pipe", posix::o_WRONLY);
        assert(files.rename("/park/pipe", "/park/tube"));
        moved("pipe", "tube");
        fd = files.publish_truncate(pending);
        assert(fd);
        s.expect(dir, n::opened, "tube");
        assert(files.close(fd.value()) && fixture.scheduler.release_description(pending.description));
        s.expect(dir, n::close_write, "tube");
        assert(files.unlink("/park/tube"));
        s.expect(dir, n::deleted, "tube");
    }

    assert(fixture.watch(s.h, "/park", n::events | n::excl_unlink) == dir);
    pending = park("/park/h", write);
    assert(files.unlink("/park/h"));
    s.expect(dir, n::deleted, "h");
    fd = files.finish_truncate(pending, 0);
    assert(fd && files.close(fd.value()) && fixture.scheduler.release_description(pending.description));
    assert(!n::available(s.h));
    assert(files.rmdir("/park"));
    s.expect(dir, n::delete_self);
    s.expect(dir, n::ignored);
}

// A directory with a watch of its own is displaced, then removed while open.
void directories(Files& fixture, const lu::ProfileData& profile)
{
    auto& files = fixture.files;
    assert(files.mkdir("/old") && files.mkdir("/new"));
    Stream s(profile);
    const auto victim = fixture.watch(s.h, "/old", n::events);
    const auto moved = fixture.watch(s.h, "/new", n::events);
    assert(files.rename("/new", "/old"));
    s.expect(victim, n::attrib | n::isdir);
    s.expect(moved, n::move_self);
    s.expect(victim, n::delete_self);
    s.expect(victim, n::ignored);
    const auto fd = files.open("/old", posix::o_RDONLY | posix::o_DIRECTORY).value();
    s.expect(moved, n::opened | n::isdir);
    assert(files.rmdir("/old") && !n::available(s.h));
    assert(files.close(fd));
    s.expect(moved, n::close_nowrite | n::isdir);
    s.expect(moved, n::delete_self);
    s.expect(moved, n::ignored);
}

// The parent learns the directory's own name, whatever the path called it.
void dots(Files& fixture, const lu::ProfileData& profile, std::string_view base = "/", bool modes = true)
{
    auto& files = fixture.files;
    const auto at = [&](std::string_view name)
    {
        PathString path;
        assert(path.assign(base) && path.append(name));
        return path;
    };
    assert(files.mkdir(at("dots").view()) && files.mkdir(at("dots/sub").view()));
    Stream s(profile);
    const auto dir = fixture.watch(s.h, at("dots").view(), n::events);
    const auto visit = [&](std::string_view path, std::string_view name)
    {
        const auto fd = files.open(path, posix::o_RDONLY | posix::o_DIRECTORY);
        assert(fd);
        s.expect(dir, n::opened | n::isdir, name);
        return fd.value();
    };
    const auto leave = [&](posix::Fd fd, std::string_view name)
    {
        assert(files.close(fd));
        s.expect(dir, n::close_nowrite | n::isdir, name);
    };
    leave(visit(at("dots/sub").view(), "sub"), "sub");
    leave(visit(at("dots/sub/.").view(), "sub"), "sub");
    assert(files.mkdir(at("dots/sub/inner").view()));
    leave(visit(at("dots/sub/inner/..").view(), "sub"), "sub");
    assert(files.chdir(at("dots/sub/inner").view()));
    leave(visit("..", "sub"), "sub");
    assert(files.chdir(at("dots/sub").view()));
    const auto held = visit(".", "sub");
    if (modes)
    {
        const u32 changed = n::attrib | n::isdir;
        assert(files.chmod(".", 0700));
        s.expect(dir, changed, "sub");
        assert(files.change_mode_at(posix::at_FDCWD, "", 0755, at_empty).ok());
        s.expect(dir, changed, "sub");
        assert(files.change_owner_at(posix::at_FDCWD, "", 0, 0, at_empty).ok());
        s.expect(dir, changed, "sub");
        // The link itself is not what the call reached.
        assert(files.symlinkat(".", posix::at_FDCWD, "inner/self"));
        assert(files.symlinkat("..", posix::at_FDCWD, "inner/up"));
        const auto link = fixture.watch(s.h, "inner", n::events);
        assert(files.chmod("inner/up", 0700));
        s.expect(dir, changed, "sub");
        assert(files.chmod("inner/self", 0700));
        s.expect(link, changed);
        assert(n::Batch{}.remove(s.h, link));
        s.expect(link, n::ignored);
        assert(files.unlink("inner/self") && files.unlink("inner/up"));
        assert(files.rename(at("dots/sub").view(), at("dots/new").view()));
        s.expect(dir, n::moved_from | n::isdir, "sub");
        s.expect(dir, n::moved_to | n::isdir, "new");
        assert(files.chmod(".", 0755));
        s.expect(dir, changed, "new");
    }
    leave(held, modes ? "new" : "sub");
    assert(files.chdir("/"));
    assert(files.rmdir(at(modes ? "dots/new/inner" : "dots/sub/inner").view()));
    assert(files.rmdir(at(modes ? "dots/new" : "dots/sub").view()));
    s.expect(dir, n::deleted | n::isdir, modes ? "new" : "sub");
    assert(files.rmdir(at("dots").view()));
    s.expect(dir, n::delete_self);
    s.expect(dir, n::ignored);
}

// The provider lists a new file's alias in the operation that names the file.
void creation(Files& fixture, std::string_view base, bool rename)
{
    auto& scheduler = fixture.scheduler;
    PathString path, other;
    assert(path.assign(base) && path.append("made") && other.assign(base) && other.append("moved"));
    const auto id = scheduler.allocate_description({}).value();
    assert(scheduler.retain_description(id));
    auto* alias = scheduler.name_description(id);
    {
        const fs::ResolveContext context{.alias = alias};
        auto made = fixture.vfs.create_file(context, path.view(), 0644, 0, 0, true);
        assert(made && n::tracked(*alias) && alias->name.view() == "made");
        assert(alias->self == n::identify(*made.value().node(), made.value().node()->metadata()));
        if (rename)
        {
            assert(fixture.files.rename(path.view(), other.view()) && alias->name.view() == "moved");
        }
        assert(!alias->unlinked && fixture.files.unlink(rename ? other.view() : path.view()) && alias->unlinked);
    }
    assert(scheduler.release_description(id) && !n::aliases[id].alias.load());
}

// Another CPU closes the slot's file and opens the next one in the middle of
// a scan, after the scanner asked for the slow path.
void reuse()
{
    struct Flag
    {
        bool value{};
        std::function<void()> stored{};

        void store(bool next)
        {
            value = next;
            if (stored)
            {
                std::exchange(stored, {})();
            }
        }

        bool load() const
        {
            return value;
        }
    };

    struct Model
    {
        std::atomic<n::Alias*> alias{};
        Flag slow{};
    } slot;

    n::Alias first, second;
    slot.alias = &first;
    slot.slow.stored = [&]
    {
        slot.alias = nullptr;
        slot.slow.value = false;
        slot.alias = &second;
    };
    // A borrowed alias has its slot marked, so its close waits for the lock.
    assert(n::borrow(slot) == &second && slot.slow.value);
    slot.slow.stored = [&] { slot.alias = nullptr; };
    assert(!n::borrow(slot) && !n::borrow(slot));
}

// A provider that lets another CPU's rename in right after its lookup.
class RaceNode final : public fs::Node
{
public:
    RaceNode* owner{};
    std::array<RaceNode*, 2> named{}; // "f" and "g"
    bool race{}, folder{};
    usize lookups{};

    std::string_view name() const override
    {
        return "race";
    }

    fs::Metadata metadata() const override
    {
        fs::Metadata result;
        result.type = owner && !folder ? fs::NodeType::regular : fs::NodeType::directory;
        result.mode = fs::mode_for(result.type, 0755);
        result.link_count = 1;
        return result;
    }

    const void* filesystem_identity() const override
    {
        return owner ? owner : this;
    }

    Node* lookup(std::string_view child) override
    {
        if (child == "..")
        {
            return owner ? owner : this;
        }
        ++lookups;
        auto* found = child == "f" ? named[0] : child == "g" ? named[1] : nullptr;
        if (std::exchange(race, false))
        {
            move();
        }
        return found;
    }

    // f moves to g, and another file takes the name f.
    void move()
    {
        std::swap(named[0], named[1]);
        n::Change change{n::moved_from, n::identify(*this, metadata()), "f"};
        change.source = n::identify(*named[1], named[1]->metadata());
        change.destination = change.parent;
        change.replacement = "g";
        change.commit();
    }

    Result<PathString> directory_path(const Node&) const override
    {
        PathString path;
        assert(path.assign(owner->named[0] == this ? "/f" : "/g"));
        return path;
    }

    Result<fs::FileBuffer> read(usize, usize) const override
    {
        return Status::unsupported("race fixture has names only");
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported("race fixture has names only");
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported("fixed race fixture");
    }

    Status chmod(u32) override
    {
        if (folder && std::exchange(race, false))
        {
            owner->move();
        }
        return {};
    }

    Status chown(u32, u32) override
    {
        return {};
    }
};

void raced(const lu::ProfileData& profile)
{
    auto fixture = std::make_unique<Files>(nullptr);
    auto& files = fixture->files;
    RaceNode root, first, second;
    first.owner = second.owner = &root;
    root.named = {&first, &second};
    assert(files.mkdir("/race") && fixture->vfs.mount("/race", root));
    Stream s(profile);
    const auto dir = fixture->watch(s.h, "/race", n::events);
    const auto moved = [&]
    {
        s.expect(dir, n::moved_from, "f");
        s.expect(dir, n::moved_to, "g");
    };
    root.race = true;
    const auto fd = files.open("/race/f", posix::o_RDONLY).value();
    moved();
    s.expect(dir, n::opened, "f");
    // The name reported is the name of the file that was opened.
    assert(fixture->scheduler.find(files.getpid())->fd_table().entry(fd)->open->node == root.named[0]);
    assert(files.close(fd));
    s.expect(dir, n::close_nowrite, "f");
    root.lookups = 0;
    root.race = true;
    assert(files.chmod("/race/f", 0700) && root.lookups == 2);
    moved();
    s.expect(dir, n::attrib, "f");
    // "." has no last name, yet a move during the call finds it as well.
    root.named = {&first, &second};
    first.folder = second.folder = first.race = true;
    assert(files.chdir("/race/f") && files.chmod(".", 0700) && !first.race);
    moved();
    s.expect(dir, n::attrib | n::isdir, "g");
    assert(files.chdir("/"));
    assert(n::Batch{}.remove(s.h, dir));
    s.expect(dir, n::ignored);
}

// 1024 frames with half of them the kernel's reserve.
void economy()
{
    constexpr usize count = 1024, reserve = 512;
    alignas(4096) static std::array<std::byte, count * 4096> backing{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<count> metadata;
    static sched::FilePages pool;
    memory::MemoryRegion region{reinterpret_cast<uptr>(backing.data()), backing.size(), memory::RegionType::usable};
    assert(frames.initialize({&region, 1}, 4096, metadata.bytes));
    assert(pool.activate(frames, sched::FilePages::Source::linker_reserved, reserve));
    std::vector<n::Handle> handles;
    const auto fill = [&](u32 uid)
    {
        for (;;)
        {
            auto made = n::create(&pool, {}, uid, false);
            if (!made)
            {
                return made.status().code();
            }
            handles.push_back(made.value());
        }
    };
    assert(fill(1) == StatusCode::process_file_limit);
    assert(handles.size() >= 16 && pool.object_count() <= reserve / 8);
    // The same user's watches come out of what the instances left.
    i32 wd = 0;
    for (u64 inode = 1;; ++inode)
    {
        auto added = n::add(handles[0], {&pool, inode}, &pool, 0, n::events, n::detach_sequence);
        if (!added)
        {
            assert(added.status().code() == StatusCode::no_space);
            break;
        }
        wd = added.value();
    }
    assert(wd > 56 && pool.object_count() <= reserve / 8);
    for (u32 uid = 2; uid < 40; ++uid)
    {
        static_cast<void>(fill(uid));
    }
    assert(pool.object_count() <= reserve / 4);
    // With no page to be had a queue still says what it lost.
    const auto stage = [&](u32 events)
    {
        for (u32 i = 0; i < events; ++i)
        {
            n::Batch batch;
            const n::Lock::Guard hold(n::lock);
            batch.stage(*n::lookup(handles[0]), {7, n::moved_from, i + 1});
        }
    };
    const auto drain = [&](n::Handle handle)
    {
        usize records = 0, lost = 0;
        while (n::available(handle))
        {
            assert(!lost);
            assert(
                n::read(
                    handle,
                    16,
                    [](u64) { return Status::success(); },
                    [&](const std::byte* bytes, usize)
                    {
                        u32 word;
                        std::memcpy(&word, bytes + 4, 4);
                        (word == n::overflow ? lost : records) += 1;
                        return true;
                    }
                )
            );
        }
        return std::pair{records, lost};
    };
    for (int cycle = 0; cycle < 2; ++cycle)
    {
        stage(n::max_events);
        const auto [records, lost] = drain(handles[0]);
        assert(records && records < n::max_events && lost == 1);
    }
    for (auto handle : handles)
    {
        n::release(handle);
    }
    handles.clear();
    assert(!pool.object_count());
    // Pages for events come with the events and go when they are read.
    handles.push_back(n::create(&pool, {}, 1, false).value());
    const auto idle = pool.object_count();
    assert(idle == 1);
    stage(n::max_events);
    assert(pool.object_count() > idle && drain(handles[0]) == std::pair(n::max_events, usize{0}));
    assert(pool.object_count() == idle);
    n::release(handles[0]);
    assert(!pool.object_count());
}

void late_watch(Files& fixture)
{
    auto& files = fixture.files;
    for (bool move : {false, true})
    {
        assert(!n::watches.load());
        fs::path_metrics = {};
        auto opened = files.open("/initial", posix::o_CREAT | posix::o_RDWR);
        assert(opened && !fs::path_metrics.notify_names && !fs::path_metrics.notify_keys);
        if (move)
        {
            assert(files.rename("/initial", "/current"));
            assert(fs::path_metrics.notify_slots == 1);
        }
        Stream s(lu::profiles[0]);
        auto wd = fixture.watch(s.h, "/", n::modify | n::close_write);
        assert(fs::path_metrics.notify_names == 1);
        std::byte byte{};
        assert(files.write(opened.value(), {&byte, 1}) && files.close(opened.value()));
        s.expect(wd, n::modify, move ? "current" : "initial");
        s.expect(wd, n::close_write, move ? "current" : "initial");
        assert(files.unlink(move ? "/current" : "/initial"));
    }
}

void ext4_names(fs::Node& root)
{
    for (auto name : {"source", "target"})
    {
        auto file = root.create_child_retained(name, {fs::NodeType::regular, 0600, 0, 0});
        assert(file && file.value()->release());
    }
    fs::path_metrics = {};
    assert(root.rename("source", root, "target"));
    assert(fs::path_metrics.directory_searches == 2);
    fs::path_metrics = {};
    assert(root.remove("target", false));
    assert(fs::path_metrics.directory_searches == 1);
}

void providers(const char* path)
{
    Disk disk(path);
    for (auto* provider : {static_cast<Disk*>(nullptr), &disk})
    {
        auto f = std::make_unique<Files>(provider);
        for (const auto& profile : lu::profiles)
        {
            changes(*f, profile);
        }
        for (const auto& profile : lu::profiles)
        {
            handles(*f, profile);
            sharing(*f, profile);
            parked(*f, profile, !provider);
            dots(*f, profile);
            directories(*f, profile);
        }
        creation(*f, "/", true);
        cold(*f, false);
        cold(*f, true);
        Stream s(lu::profiles[1]);
        if (provider)
        {
            ext4_names(*f->ext4.root());
            f->watch(s.h, "/", n::created);
            disk.reject = true;
            assert(!f->files.mkdir("/fail"));
        }
        else
        {
            late_watch(*f);
            assert(f->files.mkdir("/mount"));
            auto mount = f->vfs.mount_ram_owned("/mount");
            assert(mount);
            auto wd = f->watch(s.h, "/mount", n::events);
            assert(f->vfs.detach(mount.value()));
            s.expect(wd, n::unmount);
            s.expect(wd, n::ignored);
        }
    }
}

// FAT has neither modes nor rename.
void fat(const char* path)
{
    Disk disk(path);
    auto provider = std::make_unique<fs::FatFileSystem>();
    auto fixture = std::make_unique<Files>(nullptr);
    auto& volume = *provider;
    auto& f = *fixture;
    assert(volume.mount(disk) && f.files.mkdir("/fat") && f.vfs.mount("/fat", *volume.root()));
    for (const auto& profile : lu::profiles)
    {
        dots(f, profile, "/fat/", false);
    }
    creation(f, "/fat/", false);
    // The volume folds case; the name is gone under every spelling.
    Stream s(lu::profiles[0]);
    const auto fd = f.files.open("/fat/file", posix::o_CREAT | posix::o_RDWR).value();
    const auto other = f.files.open("/fat/FILE", posix::o_RDWR).value();
    const auto dir = f.watch(s.h, "/fat", n::events | n::excl_unlink);
    fs::path_metrics = {};
    assert(f.files.unlink("/fat/File"));
    assert(fs::path_metrics.fat_searches == 1);
    s.expect(dir, n::deleted, "file");
    // A retained empty file can grow after a successful clean publication.
    assert(volume.sync());
    assert(f.files.ftruncate(fd, 512));
    const auto before = disk.flushes;
    fs::path_metrics = {};
    assert(volume.sync().code() == StatusCode::busy);
    assert(fs::path_metrics.orphan_checks == 1 && disk.flushes == before);
    assert(f.files.close(fd) && f.files.close(other));
    fs::path_metrics = {};
    assert(volume.sync() && !fs::path_metrics.orphan_checks && disk.flushes == before + 2);
    assert(volume.sync() && !fs::path_metrics.orphan_checks && disk.flushes == before + 3);
    assert(n::Batch{}.remove(s.h, dir));
    s.expect(dir, n::ignored);
}

int main(int argc, char** argv)
{
    assert(argc == 4);
#ifdef OK_HOSTED_LOCK_MODEL
    const smp::ScopedHostedCpu cpu{0};
#endif
    providers(argv[1]);
    providers(argv[2]);
    fat(argv[3]);
    for (const auto& profile : lu::profiles)
    {
        instance(profile);
        marks(profile);
        loss(profile);
    }
    raced(lu::profiles[0]);
    reuse();
    quota();
    economy();
    std::array<n::Handle, n::max_instances> handles;
    for (auto& handle : handles)
    {
        handle = n::create(nullptr, {}, 17, false).value();
    }
    assert(n::create(nullptr, {}, 17, false).status().code() == StatusCode::process_file_limit);
    n::release(n::create(nullptr, {}, 18, false).value());
    for (auto handle : handles)
    {
        n::release(handle);
    }
    assert(!smp::lock_violation_count(0));
    assert(!smp::check_total(smp::KernelCheck::class_rule));
    assert(!smp::check_total(smp::KernelCheck::held));
    std::puts("PASS hosted RAM, legacy and durable ext4 inotify, queue, quota and ten Linux layouts");
}
