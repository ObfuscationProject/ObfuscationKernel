#include "../../src/fs/inotify.hpp"
#include "ext4_realtime_model.hpp"
#include "ok/abi/linux_user.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/posix/posix.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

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
        assert(file);
    }

    ~Disk()
    {
        std::fclose(file);
    }

    driver::BlockGeometry geometry() const override
    {
        return {32768, 512, true};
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
        return {};
    }

    bool reject{};
    std::FILE* file;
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
    assert(m.notify_checks == 128 && !m.notify_locks && !m.notify_pages);
    assert(files.unlink("/cold"));
    if (unrelated)
    {
        assert(files.rmdir("/other"));
        watcher.expect(1, n::ignored);
    }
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
        }
        cold(*f, false);
        cold(*f, true);
        Stream s(lu::profiles[1]);
        if (provider)
        {
            f->watch(s.h, "/", n::created);
            disk.reject = true;
            assert(!f->files.mkdir("/fail"));
        }
        else
        {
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

int main(int argc, char** argv)
{
    assert(argc == 3);
#ifdef OK_HOSTED_LOCK_MODEL
    const smp::ScopedHostedCpu cpu{0};
#endif
    providers(argv[1]);
    providers(argv[2]);
    for (const auto& profile : lu::profiles)
    {
        instance(profile);
        marks(profile);
        loss(profile);
    }
    quota();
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
