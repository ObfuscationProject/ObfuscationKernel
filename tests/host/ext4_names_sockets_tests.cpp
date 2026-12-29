#include "ext4_realtime_model.hpp"
// Hosted POSIX + VFS + the durable ext4 writer (scope=model): names up to
// 255 bytes through lookup, create, rename, link, unlink and directory
// reads, and AF_UNIX pathname sockets bound as ext4 socket inodes. No guest
// CPU or transport. scripts/test_ext4_names_sockets.py runs it on journalled
// mke2fs images and checks the result with e2fsck and debugfs.
//
//   ext4-names-sockets IMAGE          mutate IMAGE in place and save it
//   ext4-names-sockets IMAGE verify   remount and check what the first run left
#include "ok/fs/ext4/layout.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
using namespace ok;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "ext4 names/sockets:%d: %s\n", __LINE__, #x);                                         \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)
using Bytes = std::vector<std::byte>;

namespace
{
class Disk final : public driver::BlockDevice
{
public:
    explicit Disk(Bytes image)
        : bytes(std::move(image))
    {
    }

    driver::BlockGeometry geometry() const override
    {
        return {bytes.size() / 512, 512, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        CHECK(first * 512 + out.size() <= bytes.size());
        std::memcpy(out.data(), bytes.data() + first * 512, out.size());
        return {};
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        CHECK(first * 512 + in.size() <= bytes.size());
        std::memcpy(bytes.data() + first * 512, in.data(), in.size());
        return {};
    }

    Status flush() override
    {
        return {};
    }

    Bytes bytes;
};

std::span<const std::byte> bytes(std::string_view s)
{
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

std::string long_name(usize length, char fill)
{
    std::string out = "n" + std::to_string(length) + "-";
    out.resize(length, fill);
    return out;
}

struct Fixture
{
    Disk disk;
    fs::Ext4FileSystem fs;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService service;
    sched::ProcessId pid{};

    explicit Fixture(Bytes image)
        : disk(std::move(image))
    {
        ok::testing::ext4_clock::set({{1700000000, 0}, {200, 1}, 1, time::RealtimeOrigin::administrator_software});
        CHECK(fs.mount(disk, fs::Ext4MountOptions{true, fs::Ext4TimestampPolicy::maintained}));
        CHECK(fs.durable_report().profile == fs::Ext4WriterProfile::durable);
        CHECK(vfs.mount("/", *fs.root()));
        CHECK(console.start());
        CHECK(service.initialize(vfs, console, scheduler));
        auto pid = scheduler.create_user_process(
            "names-sockets",
            arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
        );
        CHECK(pid);
        this->pid = pid.value();
        CHECK(service.activate(pid.value()));
        CHECK(service.set_identity(0, 0));
    }
};

std::vector<std::string> listing(posix::PosixService& service, const std::string& path)
{
    auto fd = service.open(path, posix::o_RDONLY | posix::o_DIRECTORY);
    CHECK(fd);
    std::vector<std::string> names;
    std::array<std::byte, 1024> buffer{}; // several long records per call, many calls
    for (;;)
    {
        auto got = service.getdents64(fd.value(), buffer);
        CHECK(got);
        if (!got.value())
        {
            break;
        }
        for (usize offset = 0; offset < got.value();)
        {
            u16 length;
            std::memcpy(&length, buffer.data() + offset + 16, 2);
            names.emplace_back(reinterpret_cast<const char*>(buffer.data() + offset + 19));
            offset += length;
        }
    }
    CHECK(service.close(fd.value()));
    std::sort(names.begin(), names.end());
    return names;
}

void write_file(posix::PosixService& service, const std::string& path, std::string_view text)
{
    auto fd = service.open(path, posix::o_CREAT | posix::o_WRONLY | posix::o_TRUNC, 0644);
    if (!fd)
    {
        std::fprintf(
            stderr,
            "open %s (%zu bytes): %.*s\n",
            path.c_str(),
            path.size(),
            int(fd.status().message().size()),
            fd.status().message().data()
        );
    }
    CHECK(fd);
    CHECK(service.write(fd.value(), bytes(text)).value() == text.size());
    CHECK(service.fsync(fd.value()));
    CHECK(service.close(fd.value()));
}

std::string read_file(posix::PosixService& service, const std::string& path)
{
    auto fd = service.open(path, posix::o_RDONLY);
    CHECK(fd);
    std::array<std::byte, 512> buffer{};
    auto got = service.read(fd.value(), buffer);
    CHECK(got);
    CHECK(service.close(fd.value()));
    return std::string(reinterpret_cast<const char*>(buffer.data()), got.value());
}

constexpr const char* dir = "/names";

Fixture* current{};

u16 description(posix::PosixService&, posix::Fd fd)
{
    return current->scheduler.find(current->pid)->fd_table().entry(fd)->description;
}

Status bind(posix::PosixService& s, posix::Fd fd, std::string_view path)
{
    return s.bind_unix_description(description(s, fd), path);
}

Status listen(posix::PosixService& s, posix::Fd fd, usize backlog)
{
    return s.listen_unix_description(description(s, fd), backlog);
}

Result<bool> connect(posix::PosixService& s, posix::Fd fd, std::string_view path)
{
    return s.connect_unix_description(description(s, fd), path);
}

void mutate(Fixture& f)
{
    auto& s = f.service;
    CHECK(s.mkdir(dir, 0755));
    CHECK(s.chdir(dir));
    // Names of every length the path parser and ext4 admit, and one beyond.
    for (const usize length : {31u, 32u, 100u, 254u, 255u})
    {
        write_file(s, long_name(length, 'a'), long_name(length, 'a'));
    }
    const auto too_long = long_name(256, 'x');
    auto refused = s.open(too_long, posix::o_CREAT | posix::o_WRONLY, 0644);
    CHECK(!refused && refused.status().code() == StatusCode::name_too_long);
    CHECK(syscall::ErrnoMapper::errno_for(refused.status()) == 36);
    CHECK(s.mkdir(too_long, 0755).code() == StatusCode::name_too_long);
    CHECK(s.stat(too_long).status().code() == StatusCode::name_too_long);
    auto& root = *f.fs.root();
    CHECK(root.lookup_child_retained(too_long).status().code() == StatusCode::name_too_long);
    CHECK(root.create_symlink(too_long, "file", 0, 0).code() == StatusCode::name_too_long);
    const usize block = root.filesystem_statistics().value().block_size;
    const auto absolute = "/names/" + long_name(255, 'a');
    const auto target = std::string(block - 1 - absolute.size(), '/') + absolute;
    CHECK(root.create_symlink("too-big", target + "a", 0, 0).code() == StatusCode::name_too_long);
    CHECK(root.create_symlink("long-link", target, 0, 0));
    std::array<std::byte, 4096> buffer{};
    auto read = s.readlinkat(posix::at_FDCWD, "/long-link", buffer);
    CHECK(read && read.value() == target.size() && !std::memcmp(buffer.data(), target.data(), target.size()));
    CHECK(s.stat("/long-link") && s.unlink("/long-link"));
    CHECK(root.link(too_long, root).code() == StatusCode::name_too_long);
    CHECK(root.rename("names", root, too_long).code() == StatusCode::name_too_long);
    CHECK(root.remove(too_long, false).code() == StatusCode::name_too_long);
    // A long directory, entered and left by name, and a long rename and link.
    const auto deep = long_name(240, 'd');
    CHECK(s.mkdir(deep, 0755));
    CHECK(s.chdir(deep));
    CHECK(s.getcwd() == "/names/" + deep);
    write_file(s, long_name(250, 'e'), "deep");
    CHECK(s.chdir(".."));
    CHECK(s.rename(long_name(100, 'a'), long_name(200, 'r')));
    CHECK(s.link(long_name(254, 'a'), long_name(230, 'l')));
    CHECK(s.unlink(long_name(31, 'a')));
    // More entries than one listing page (32): getdents pages through them.
    CHECK(s.mkdir("many", 0755));
    for (usize i = 0; i < 70; ++i)
    {
        char tail[16];
        std::snprintf(tail, sizeof(tail), "-%03zu", i);
        write_file(s, "many/" + long_name(150, 'm') + tail, "");
    }
    // An AF_UNIX listener on ext4: bind creates the socket inode, connect finds it.
    auto listener = s.unix_socket(0);
    CHECK(listener);
    CHECK(bind(s, listener.value(), "wayland-0"));
    CHECK(listen(s, listener.value(), 4));
    auto client = s.unix_socket(0);
    CHECK(client);
    auto connected = connect(s, client.value(), "/names/wayland-0");
    CHECK(connected && connected.value());
    auto stat = s.stat("wayland-0");
    CHECK(stat && stat.value().type == fs::NodeType::socket && stat.value().size == 0);
    CHECK((stat.value().mode & fs::mode_type_mask) == fs::mode_socket);
    // Linux stat needs a block count.
    CHECK(stat.value().attributes.has(fs::Attribute::blocks512) && !stat.value().blocks);
    // A server narrows its address after bind, as multiprocessing does.
    CHECK(s.change_mode_at(posix::at_FDCWD, "wayland-0", 0600).ok());
    CHECK(s.stat("wayland-0").value().mode == (fs::mode_socket | 0600));
    CHECK(!s.open("wayland-0", posix::o_RDONLY));
    auto second = s.unix_socket(0);
    CHECK(second);
    // An address holds 108 name bytes, and getsockname answers with the name. A
    // longer one is refused whole: no node, whole or cut, and the socket stays unbound.
    for (const usize length : {109u, 255u})
    {
        const auto name = long_name(length, 's');
        const auto refused_bind = bind(s, second.value(), name);
        CHECK(!refused_bind && refused_bind.code() == StatusCode::overflow);
        CHECK(!s.stat(name) && !s.stat(name.substr(0, 108)) && !s.stat(name.substr(0, 107)));
    }
    const auto longest = long_name(108, 's');
    CHECK(bind(s, second.value(), longest));
    const auto bound = f.scheduler.unix_name(description(s, second.value()), false);
    CHECK(bound && bound.value().view() == longest);
    // The socket inode itself takes any name that ext4 admits.
    {
        auto parent = f.vfs.resolve({}, dir);
        CHECK(parent);
        CHECK(f.vfs.create_socket({.start = parent.value().handle()}, long_name(255, 's'), 0755));
    }
    auto rebind = s.unix_socket(0);
    CHECK(rebind);
    auto busy = bind(s, rebind.value(), "wayland-0");
    CHECK(!busy && busy.code() == StatusCode::already_exists); // EADDRINUSE at the socket call
    // Closing the listener releases the provider node; the path stays (as on
    // Linux): a connect is refused and a new listener needs it unlinked first.
    CHECK(s.close(listener.value()));
    CHECK(s.close(client.value()));
    CHECK(s.close(rebind.value()));
    CHECK(s.close(second.value()));
    auto refused_connect = s.unix_socket(0);
    CHECK(refused_connect);
    auto stale = connect(s, refused_connect.value(), "wayland-0");
    CHECK(stale && !stale.value()); // ECONNREFUSED: no live listener
    CHECK(s.close(refused_connect.value()));
    auto temporary = s.unix_socket(0);
    CHECK(temporary && bind(s, temporary.value(), "gone-socket"));
    CHECK(s.unlink("gone-socket"));
    CHECK(s.close(temporary.value()));
    CHECK(s.mkfifoat(posix::at_FDCWD, "fifo", 0600));
    CHECK(s.mkfifoat(posix::at_FDCWD, "fifo", 0600).code() == StatusCode::already_exists);
    CHECK(s.rename("fifo", "moved") && s.rename("moved", "fifo"));
    // O_PATH only names the pipe: no peer to wait for.
    const auto named = s.open("fifo", posix::o_PATH);
    CHECK(named && s.close(named.value()));
    CHECK(f.fs.sync());
}

void verify(Fixture& f)
{
    auto& s = f.service;
    const auto names = listing(s, dir);
    std::vector<std::string> expected{
        long_name(32, 'a'),
        long_name(254, 'a'),
        long_name(255, 'a'),
        long_name(240, 'd'),
        long_name(200, 'r'),
        long_name(230, 'l'),
        "many",
        "wayland-0",
        "fifo",
        long_name(108, 's'),
        long_name(255, 's')
    };
    std::sort(expected.begin(), expected.end());
    CHECK(names == expected);
    CHECK(s.chdir(dir));
    CHECK(read_file(s, long_name(255, 'a')) == long_name(255, 'a'));
    CHECK(read_file(s, long_name(200, 'r')) == long_name(100, 'a'));
    auto linked = s.stat(long_name(230, 'l'));
    CHECK(linked && linked.value().link_count == 2);
    CHECK(s.chdir(long_name(240, 'd')));
    CHECK(read_file(s, long_name(250, 'e')) == "deep");
    CHECK(s.chdir(".."));
    const auto many = listing(s, "many");
    CHECK(many.size() == 70 && many.front() == long_name(150, 'm') + "-000");
    for (const auto& name : {std::string("wayland-0"), long_name(108, 's'), long_name(255, 's')})
    {
        auto stat = s.stat(name);
        CHECK(stat && stat.value().type == fs::NodeType::socket);
        CHECK(name != "wayland-0" || stat.value().mode == (fs::mode_socket | 0600));
    }
    const auto fifo = s.stat("fifo");
    CHECK(
        fifo && fifo.value().type == fs::NodeType::fifo && fifo.value().mode == (fs::mode_fifo | 0600)
        && !fifo.value().blocks
    );
    const auto both = s.open("fifo", posix::o_RDWR);
    CHECK(both && s.unlink("fifo"));
    CHECK(s.fstat(both.value()).value().link_count == 0);
    const std::array sent{std::byte{42}};
    std::array<std::byte, 1> received{};
    CHECK(s.write(both.value(), sent).value() == 1 && s.read(both.value(), received).value() == 1 && sent == received);
    CHECK(s.close(both.value()));
    // A new listener on a path whose socket inode remains: unlink, then bind.
    CHECK(s.unlink("wayland-0"));
    auto listener = s.unix_socket(0);
    CHECK(listener && bind(s, listener.value(), "wayland-0"));
    CHECK(listen(s, listener.value(), 1));
    auto client = s.unix_socket(0);
    CHECK(client);
    auto connected = connect(s, client.value(), "wayland-0");
    CHECK(connected && connected.value());
    CHECK(s.close(client.value()));
    CHECK(s.close(listener.value()));
    CHECK(f.fs.sync());
}
} // namespace

int main(int argc, char** argv)
{
    testing::ext4_clock::reset();
    CHECK(argc == 2 || argc == 3);
    auto* file = std::fopen(argv[1], "rb");
    CHECK(file);
    CHECK(!std::fseek(file, 0, SEEK_END));
    const auto size = std::ftell(file);
    CHECK(size > 0);
    std::rewind(file);
    Bytes image(static_cast<usize>(size));
    CHECK(std::fread(image.data(), 1, image.size(), file) == image.size());
    std::fclose(file);
    auto* fixture = new Fixture(std::move(image));
    current = fixture;
    const bool verifying = argc == 3 && !std::strcmp(argv[2], "verify");
    if (verifying)
    {
        verify(*fixture);
    }
    else
    {
        mutate(*fixture);
    }
    CHECK(fixture->fs.sync());
    file = std::fopen(argv[1], "wb");
    CHECK(file);
    CHECK(std::fwrite(fixture->disk.bytes.data(), 1, fixture->disk.bytes.size(), file) == fixture->disk.bytes.size());
    std::fclose(file);
    std::printf(
        "PASS ext4 names/sockets %s: 255-byte names, ENAMETOOLONG at 256, paged getdents, "
        "AF_UNIX bind/connect on ext4 socket inodes\n",
        verifying ? "verify" : "mutate"
    );
    return 0;
}
