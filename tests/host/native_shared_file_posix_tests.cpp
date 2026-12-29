// Actual POSIX/OFD ownership with hosted frame aliases; no native PTE execution.
#include "ok/posix/posix.hpp"
#include "ok/user/native_shared_files.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
using namespace ok;
using Store = user::native::SharedMemoryFiles;
static usize checks{};
#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(value))                                                                                 \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value);                                           \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

std::span<const std::byte> bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

template <usize Pages>
struct FixtureWith
{
    alignas(4096) std::array<std::byte, Pages * 4096> backing{};
    memory::FrameAllocator frames;
    memory::FrameMetadataStorage<2048> frames_metadata;
    user::native::NativePagePool pool;
    Store store, alternative;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService service;

    FixtureWith()
    {
        const memory::MemoryRegion region{
            reinterpret_cast<uptr>(backing.data()),
            backing.size(),
            memory::RegionType::usable
        };
        CHECK(frames.initialize({&region, 1}, 4096, frames_metadata.bytes));
        CHECK(
            pool.activate(frames, user::native::NativePagePool::Source::linker_reserved, Pages - 32)
        ); // The object tables come from the reserve.
        CHECK(store.bind(pool) && alternative.bind(pool));
        CHECK(scheduler.set_shared_memory_files(store));
        CHECK(console.start() && service.initialize(vfs, console, scheduler));
        CHECK(service.set_identity(1200, 1300));
    }

    ~FixtureWith()
    {
        CHECK(scheduler.drain_all_resources());
        const auto ledger = store.ledger();
        CHECK(!ledger.files && !ledger.aliases && !ledger.retained_frames && !ledger.reserved_cells);
        CHECK(pool.user_count() == 0);
    }

    user::native::SharedFileHandle handle(posix::Fd fd)
    {
        const auto* process = scheduler.find(service.getpid());
        const auto* slot = process ? process->fd_table().entry(fd) : scheduler.boot_resources().files.entry(fd);
        CHECK(slot && slot->used);
        const auto* description = scheduler.open_description(slot->description);
        CHECK(description && description->native_shared_file);
        return description->native_shared_file;
    }

    posix::Fd file()
    {
        auto made = service.memfd_create("English notes buffer", posix::mfd_ALLOW_SEALING | posix::mfd_CLOEXEC);
        CHECK(made);
        return made.value();
    }
};

using Fixture = FixtureWith<64>;
// Room for the objects of a full descriptor table.
using LargeFixture = FixtureWith<1024>;

template <class Used = Fixture, class Function>
void test(Function function)
{
    alignas(Used) static std::array<std::byte, sizeof(Used)> storage{};
    auto& fixture = *::new (storage.data()) Used;
    function(fixture);
    fixture.~Used();
}

void named_files(Fixture& f)
{
    using namespace posix;
    auto& service = f.service;
    CHECK(f.vfs.mount_shm(f.store.storage()));
    const auto parent = f.scheduler.create_user_process(
        "shm-owner",
        arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
    );
    CHECK(parent && service.activate(parent.value()) && service.set_identity(1200, 1300));
    CHECK(service.mkdir("/dev/shm/nested"));
    constexpr auto path = "/dev/shm/data";
    constexpr auto nested = "/dev/shm/nested/moved";
    constexpr auto create = o_CREAT | o_EXCL | o_RDWR;
    auto opened = service.open(path, create, 0600);
    CHECK(opened);
    const auto fd = opened.value();
    CHECK(service.open(path, create, 0600).status().code() == StatusCode::already_exists);
    CHECK(service.fcntl(fd, f_GET_SEALS, 0).value() == Store::seal_seal);
    CHECK(service.fcntl(fd, f_ADD_SEALS, 2).status().code() == StatusCode::permission);
    CHECK(!f.pool.user_count());
    CHECK(service.ftruncate(fd, 8192));
    auto stat = service.fstat(fd);
    CHECK(stat && stat.value().size == 8192 && stat.value().blocks == 16 && stat.value().link_count == 1);
    CHECK(stat.value().mode == (fs::mode_regular | 0600) && stat.value().uid == 1200 && stat.value().gid == 1300);
    auto usage = service.statfs(fd, "");
    CHECK(usage && usage.value().blocks == 32 && usage.value().free_blocks == 30);
    CHECK(service.fallocate(fd, 3, 0, 8192));
    CHECK(service.fstat(fd).value().blocks == 0 && service.statfs(fd, "").value().free_blocks == 32);
    auto filler = service.open("/dev/shm/filler", create, 0600);
    CHECK(filler && service.ftruncate(filler.value(), 31 * 4096));
    CHECK(service.fallocate(fd, 1, 0, 8192).code() == StatusCode::no_space);
    CHECK(service.fstat(fd).value().blocks == 0 && service.statfs(fd, "").value().free_blocks == 1);
    CHECK(service.close(filler.value()) && service.unlink("/dev/shm/filler"));
    CHECK(service.fallocate(fd, 1, 4096, 4096));
    CHECK(service.fstat(fd).value().blocks == 8 && service.statfs(fd, "").value().free_blocks == 31);
    CHECK(service.write(fd, bytes("one")).value() == 3);
    CHECK(service.pwrite(fd, bytes("across"), 4093).value() == 6);
    const auto child = service.fork();
    CHECK(child && service.activate(child.value()));
    CHECK(service.close(fd));
    CHECK(service.set_identity(1201, 1300));
    CHECK(!service.open(path, o_RDWR) && !service.unlink(path));
    CHECK(service.set_identity(1200, 1300));
    auto second = service.open(path, o_RDWR | o_APPEND);
    CHECK(second);
    CHECK(service.write(second.value(), {}).value() == 0);
    CHECK(service.seek(second.value(), 0, SeekWhence::current).value() == 0);
    std::array<std::byte, 6> data{};
    CHECK(service.read(second.value(), data).value() == 6 && !std::memcmp(data.data(), "one", 3));
    CHECK(service.pread(second.value(), data, 4093).value() == 6 && !std::memcmp(data.data(), "across", 6));
    CHECK(service.write(second.value(), bytes("tail")).value() == 4);
    CHECK(service.close(second.value()));
    CHECK(service.activate(parent.value()));
    CHECK(service.seek(fd, 0, SeekWhence::current).value() == 3);
    CHECK(service.fstat(fd).value().size == 8196 && service.fstat(fd).value().blocks == 24);
    CHECK(service.ftruncate(fd, 4094) && service.ftruncate(fd, 8192));
    CHECK(
        service.pread(fd, data, 4093).value() == 6 && data[0] == std::byte{'a'} && data[1] == std::byte{}
        && data[3] == std::byte{}
    );
    CHECK(service.link(path, nested) && service.fstat(fd).value().link_count == 2);
    auto listing = f.vfs.list("/dev/shm/nested");
    CHECK(listing && listing.value().count == 1 && listing.value().entries[0].name.view() == "moved");
    CHECK(listing.value().entries[0].metadata.size == 8192);
    CHECK(service.unlink(path));
    auto replacement = service.open(path, create, 0600);
    CHECK(replacement && service.ftruncate(replacement.value(), 4096) && service.close(replacement.value()));
    CHECK(service.rename(nested, path) && f.pool.user_count() == 2);
    CHECK(service.close(fd));
    auto reopened = service.open(path, o_RDWR | o_TRUNC);
    CHECK(reopened && !service.fstat(reopened.value()).value().size && !f.pool.user_count());
    CHECK(service.ftruncate(reopened.value(), 8192));
    const auto* process = f.scheduler.find(parent.value());
    const auto* slot = process->fd_table().entry(reopened.value());
    auto handle = f.vfs.shm_file(f.scheduler.open_description(slot->description)->node);
    CHECK(handle);
    auto frame = f.store.page(handle, 1);
    CHECK(frame && f.store.retain_alias(frame.value()));
    reinterpret_cast<std::byte*>(frame.value().address)[1904] = std::byte{22};
    CHECK(service.pread(reopened.value(), data, 6000).value() == 6 && data[0] == std::byte{22});
    CHECK(service.unlink(path) && !service.open(path, o_RDWR));
    CHECK(service.pwrite(reopened.value(), bytes("end"), 8 * 4096).value() == 3);
    CHECK(f.store.file_page(frame.value()).value().handle == handle && f.store.info(handle).value().aliases == 1);
    CHECK(service.ftruncate(reopened.value(), 8192) && f.store.owns(frame.value()));
    CHECK(!service.fstat(reopened.value()).value().link_count && service.close(reopened.value()));
    CHECK(f.store.valid(handle) && f.store.mount_usage().used == 2);
    auto fresh = service.open(path, create, 0600);
    CHECK(fresh && service.ftruncate(fresh.value(), 31 * 4096).code() == StatusCode::no_space);
    CHECK(!service.fstat(fresh.value()).value().size && f.store.mount_usage().used == 2);
    CHECK(f.store.retain_mapping(handle, 1) && f.pool.pin(frame.value()) && f.pool.pin(frame.value()));
    CHECK(f.store.release_alias(frame.value()) && f.store.release_mapping(handle.slot) && !f.store.valid(handle));
    CHECK(service.statfs(fresh.value(), "").value().free_blocks == 31 && f.pool.pending_count() == 1);
    CHECK(f.pool.unpin(frame.value()));
    CHECK(service.ftruncate(fresh.value(), 32 * 4096).code() == StatusCode::no_space);
    CHECK(f.pool.unpin(frame.value()) && service.statfs(fresh.value(), "").value().free_blocks == 32);
    CHECK(service.ftruncate(fresh.value(), 32 * 4096) && service.close(fresh.value()));
    CHECK(f.vfs.detach_shm() && !f.pool.user_count() && !f.store.mount_usage().used);
}

// The files of a VFS that goes away while the store lives go back.
void ram_files_end_with_their_filesystem(Fixture& f)
{
    {
        auto vfs = std::make_unique<fs::VirtualFileSystem>();
        CHECK(vfs->mount_shm(f.store.storage()));
        CHECK(vfs->create("/tmp/file", fs::NodeType::regular) && vfs->write_file("/tmp/file", bytes("file")));
        CHECK(f.pool.user_count() == 1);
    }
    CHECK(!f.pool.used_count() && !f.store.ledger().files);
}

// With the storage bound every RAM directory keeps files of any size and any
// number of names, not only /dev/shm.
void large_ram_filesystem(LargeFixture& f)
{
    using namespace posix;
    auto& service = f.service;
    const auto before = f.vfs.lookup("/tmp")->filesystem_statistics().value();
    CHECK(before.files == fs::built_in_ram_nodes);
    static bool refuse_release;
    auto storage = f.store.storage();
    storage.release = [](Store& files, user::native::SharedFileHandle handle) -> Status
    {
        const auto status = files.storage().release(files, handle);
        return refuse_release ? Status::fault("injected release refusal") : status;
    };
    CHECK(f.vfs.mount_shm(storage));
    const auto user = f.scheduler.create_user_process(
        "ram-owner",
        arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
    );
    CHECK(user && service.activate(user.value()));
    CHECK(f.vfs.lookup("/tmp")->filesystem_statistics().value().files == fs::max_ram_nodes);

    {
        const auto long_name = "/tmp/" + std::string(255, 't');
        const auto target = std::string(4095 - long_name.size(), '/') + long_name;
        const auto file = service.open(long_name, o_CREAT | o_EXCL | o_RDWR, 0600);
        CHECK(file && service.close(file.value()));
        const auto name = [](usize i) { return (i % 2 ? "/tmp/link" : "/dev/shm/link") + std::to_string(i); };
        for (usize i = 0; i < 100; ++i)
        {
            CHECK(service.symlinkat(target, at_FDCWD, name(i)));
        }
        auto held = f.vfs.resolve({}, name(0), fs::FinalComponent::no_follow);
        CHECK(held && service.link(name(0), "/dev/shm/alias"));
        CHECK(service.unlink("/dev/shm/alias"));
        for (usize i = 0; i < 100; ++i)
        {
            CHECK(service.stat(name(i)) && service.unlink(name(i)));
        }
        std::array<std::byte, 4096> buffer{};
        auto read = held.value().node()->read_link(buffer);
        CHECK(read && read.value() == target.size() && !std::memcmp(buffer.data(), target.data(), target.size()));
        CHECK(held.value().release() && service.unlink(long_name));
        CHECK(!f.pool.user_count() && !f.store.ledger().files);
    }

    // One file of twenty pages: across a page, a hole, its size, no loss.
    const auto fd = service.open("/tmp/large", o_CREAT | o_EXCL | o_RDWR, 0600).value();
    CHECK(service.pwrite(fd, bytes("edge"), 4094).value() == 4);
    CHECK(service.pwrite(fd, bytes("end"), 20 * 4096 - 3).value() == 3);
    std::array<std::byte, 4> data{};
    CHECK(service.pread(fd, data, 4094).value() == 4 && !std::memcmp(data.data(), "edge", 4));
    CHECK(service.pread(fd, data, 10 * 4096).value() == 4 && data[0] == std::byte{});
    const auto status = service.fstat(fd).value();
    CHECK(status.size == 20 * 4096 && status.block_size == 4096);
    CHECK(status.attributes.modification.source == fs::TimestampSource::maintained_ram);
    CHECK(
        f.vfs.lookup("/tmp")->filesystem_statistics().value().free_blocks
        < before.free_blocks + f.store.mount_usage().limit
    );
    // Emptied, the file keeps neither pages nor their index.
    CHECK(service.ftruncate(fd, 0) && !f.pool.user_count());
    const auto emptied = f.pool.used_count();
    CHECK(service.write(fd, bytes("again")).value() == 5 && service.ftruncate(fd, 0));
    CHECK(f.pool.used_count() == emptied && service.close(fd) && service.unlink("/tmp/large"));

    // A directory of more names than an index holds, and than the VFS's own nodes.
    constexpr usize names = 900;
    char path[40];
    CHECK(service.mkdir("/tmp/many"));
    const auto name = [&](usize i) -> const char*
    {
        std::snprintf(path, sizeof(path), "/tmp/many/n%zu", i);
        return path;
    };
    for (usize round = 0; round < 2; ++round)
    {
        for (usize i = 0; i < names; ++i)
        {
            CHECK(f.vfs.create(name(i), i % 3 ? fs::NodeType::regular : fs::NodeType::directory));
        }
        CHECK(f.vfs.create(name(5), fs::NodeType::regular).code() == StatusCode::already_exists);
        const auto pages = f.vfs.ram_node_pages();
        CHECK(pages && pages <= (names - fs::built_in_ram_nodes + 16) / (4096 / sizeof(fs::RamNode)) + 1);
        usize seen = 0;
        for (;;)
        {
            const auto part = f.vfs.lookup("/tmp/many")->list_from(seen);
            CHECK(part);
            seen += part.value().count;
            if (!part.value().count)
            {
                break;
            }
        }
        CHECK(seen == names);
        // Every name is found, renamed within the directory and removed.
        for (usize i = 0; i < names; ++i)
        {
            CHECK(f.vfs.stat(name(i)).value().type == (i % 3 ? fs::NodeType::regular : fs::NodeType::directory));
            CHECK(i % 3 ? service.unlink(name(i)) : service.rmdir(name(i)));
        }
        CHECK(f.vfs.ram_node_pages() == pages && !f.store.ledger().files);
    }
    CHECK(service.rmdir("/tmp/many"));

    // Contents left at shutdown go back; a second pass finds nothing.
    const auto left = service.open("/tmp/left", o_CREAT | o_RDWR, 0600).value();
    CHECK(service.write(left, bytes("left")).value() == 4 && service.close(left) && f.pool.user_count() == 1);
    CHECK(f.vfs.retire_ram_contents() && !f.pool.user_count() && !f.store.ledger().files);
    CHECK(f.vfs.retire_ram_contents());

    // A mounted tree with nested directories is taken down without a list.
    const auto mount = f.vfs.mount_ram_owned("/tmp");
    CHECK(mount && service.mkdir("/tmp/a") && service.mkdir("/tmp/a/b") && service.mkdir("/tmp/a/b/c"));
    CHECK(f.vfs.create("/tmp/a/b/x", fs::NodeType::regular) && f.vfs.create("/tmp/a/y", fs::NodeType::regular));
    CHECK(service.mkdir("/tmp/d") && f.vfs.create("/tmp/d/z", fs::NodeType::regular));
    const auto free = f.vfs.lookup("/")->filesystem_statistics().value().free_files;
    CHECK(f.vfs.detach(mount.value()) && !f.store.ledger().files);
    CHECK(f.vfs.lookup("/")->filesystem_statistics().value().free_files == free + 8);

    // A refused release of contents is reported, and the tree is still gone.
    const auto refused = f.vfs.mount_ram_owned("/tmp");
    CHECK(
        refused && f.vfs.create("/tmp/kept", fs::NodeType::regular) && f.vfs.create("/tmp/after", fs::NodeType::regular)
    );
    CHECK(f.vfs.write_file("/tmp/kept", bytes("kept")));
    refuse_release = true;
    CHECK(!f.vfs.detach(refused.value()) && !f.vfs.stat("/tmp/kept"));
    CHECK(f.vfs.ram_mount_count() == 1); // /dev/shm

    refuse_release = false;
    CHECK(!f.pool.user_count() && !f.store.ledger().files);
    CHECK(!f.vfs.shutdown_reference_status()); // Kept for the shutdown report.
}

int main()
{
    test(
        [](Fixture& f)
        {
            const auto fd = f.file();
            auto& service = f.service;
            CHECK(service.fallocate(fd, 0, 0, 8192));
            CHECK(service.pwrite(fd, bytes("abcdef"), 4093).value() == 6);
            const auto frame = f.store.page(f.handle(fd), 0).value();
            CHECK(f.store.retain_alias(frame));
            CHECK(service.fallocate(fd, 3, 4094, 4));
            CHECK(reinterpret_cast<const std::byte*>(frame.address)[4094] == std::byte{});
            CHECK(f.store.release_alias(frame));
            std::array<std::byte, 6> result{};
            CHECK(service.pread(fd, result, 4093).value() == 6 && !std::memcmp(result.data(), "a\0\0\0\0f", 6));
            CHECK(service.fallocate(fd, 3, 4096, 8192));
            CHECK(service.fstat(fd).value().size == 8192 && service.fstat(fd).value().blocks == 8);
            CHECK(
                service.pread(fd, result, 4096).value() == 6 && result == decltype(result){} && f.pool.user_count() == 1
            );
            const auto restored = f.store.page(f.handle(fd), 1);
            CHECK(restored && f.pool.user_count() == 2);
            CHECK(f.pool.pin(restored.value()));
            CHECK(service.fallocate(fd, 3, 4096, 4096) && f.pool.user_count() == 2);
            CHECK(f.pool.unpin(restored.value()));
            CHECK(service.fallocate(fd, 3, 4096, 4096) && f.pool.user_count() == 1);
            CHECK(service.pwrite(fd, bytes("z"), 4097).value() == 1 && f.pool.user_count() == 2);
            CHECK(service.pread(fd, result, 4096).value() == 6 && !std::memcmp(result.data(), "\0z\0\0\0\0", 6));
            CHECK(service.fallocate(fd, 3, 4096, 4096) && service.ftruncate(fd, 6000) && service.ftruncate(fd, 8192));
            CHECK(service.fallocate(fd, 16, 0, 1).code() == StatusCode::unsupported);
            CHECK(service.fcntl(fd, posix::f_ADD_SEALS, 8));
            CHECK(service.fallocate(fd, 3, 4093, 1).code() == StatusCode::permission);
            CHECK(service.pread(fd, result, 4093).value() == 6 && result[0] == std::byte{'a'});
            CHECK(service.close(fd));
        }
    );
    test(named_files);
    test<LargeFixture>(large_ram_filesystem);
    test(ram_files_end_with_their_filesystem);
    test(
        [](Fixture& f)
        {
            const auto fd = f.file();
            CHECK(f.service.ftruncate(fd, 8192));
            const auto duplicate = f.service.duplicate(fd).value();
            CHECK(f.service.pwrite(fd, bytes("Notes saved\n"), 0).value() == 12);
            CHECK(f.service.pwrite(fd, bytes("English tail"), 4092).value() == 12);
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 14));
            CHECK(f.service.seek(fd, 19, posix::SeekWhence::set).value() == 19);
            const auto handle = f.handle(fd);
            const auto frame = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(frame));
            CHECK(f.service.fcntl(duplicate, posix::f_ADD_SEALS, 8));
            const posix::IoVector vectors[]{
                {reinterpret_cast<uptr>("Changed"), 7},
                {reinterpret_cast<uptr>("again"), 5}
            };
            CHECK(f.service.write(duplicate, bytes("Changed")).status().code() == StatusCode::permission);
            CHECK(f.service.pwrite(fd, bytes("Changed"), 0).status().code() == StatusCode::permission);
            CHECK(f.service.writev(fd, vectors).status().code() == StatusCode::permission);
            CHECK(
                f.service.pwrite_with_policy<posix::PositionedWritePolicy::linux_append>(fd, bytes("Changed"), 0, 8192)
                    .status()
                    .code()
                == StatusCode::permission
            );
            CHECK(f.service.seek(duplicate, 0, posix::SeekWhence::current).value() == 19);
            CHECK(f.service.write(fd, {}).value() == 0 && f.service.pwrite(fd, {}, 0).value() == 0);
            const posix::IoVector empty[]{{0, 0}, {0, 0}};
            CHECK(f.service.writev(fd, empty).value() == 0);
            CHECK(f.service.seek(duplicate, 0, posix::SeekWhence::current).value() == 19);
            CHECK(f.service.fcntl(fd, posix::f_SETFL, posix::o_APPEND));
            CHECK(f.service.write(fd, bytes("Changed")).status().code() == StatusCode::permission);
            CHECK(f.service.write(fd, {}).value() == 0);
            CHECK(f.service.seek(duplicate, 0, posix::SeekWhence::current).value() == 19);
            std::array<std::byte, 12> output{};
            CHECK(f.service.pread(fd, output, 0).value() == 12 && std::memcmp(output.data(), "Notes saved\n", 12) == 0);
            CHECK(
                f.service.pread(fd, output, 4092).value() == 12 && std::memcmp(output.data(), "English tail", 12) == 0
            );
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 1));
            CHECK(f.service.fcntl(fd, posix::f_GET_SEALS, 0).value() == 15);
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 0).status().code() == StatusCode::permission);
            CHECK(f.service.close(fd) && f.service.close(duplicate));
            CHECK(f.store.check_mapping_write(frame).code() == StatusCode::denied);
            CHECK(f.store.release_alias(frame));
        }
    );
    test(
        [](Fixture& f)
        {
            // Without MFD_ALLOW_SEALING the file is sealed against seals (Linux).
            const auto plain = f.service.memfd_create("flags", 0);
            CHECK(plain);
            CHECK(f.service.fcntl(plain.value(), posix::f_GETFD, 0).value() == 0);
            CHECK(f.service.fcntl(plain.value(), posix::f_GET_SEALS, 0).value() == 1);
            CHECK(f.service.fcntl(plain.value(), posix::f_ADD_SEALS, 2).status().code() == StatusCode::permission);
            CHECK(f.service.close(plain.value()));
            CHECK(!f.service.memfd_create("flags", posix::mfd_ALLOW_SEALING | 4));
            const auto fd = f.file();
            const auto handle = f.handle(fd);
            CHECK(f.store.ledger().files == 1 && !f.pool.user_count());
            const auto empty = f.service.fstat(fd).value();
            CHECK(empty.size == 0 && empty.uid == 1200 && empty.gid == 1300);
            CHECK(empty.link_count == 0 && empty.mode == fs::mode_for(fs::NodeType::regular, 0600));
            CHECK(empty.attributes.has(fs::Attribute::inode) && empty.attributes.inode != 0);
            CHECK(empty.provider == posix::FileStatusProvider::volatile_shared_file);
            CHECK(
                empty.attributes.valid
                == (static_cast<u32>(fs::Attribute::inode) | static_cast<u32>(fs::Attribute::blocks512))
            );
            CHECK(
                !empty.attributes.has(fs::Attribute::device) && !empty.attributes.has(fs::Attribute::access_time)
                && !empty.attributes.has(fs::Attribute::modification_time)
                && !empty.attributes.has(fs::Attribute::change_time)
            );
            CHECK(empty.attributes.device == fs::FilesystemDevice{});
            for (const auto* time :
                 {&empty.attributes.access, &empty.attributes.modification, &empty.attributes.change})
            {
                CHECK(time->source == fs::TimestampSource::unavailable && !time->seconds && !time->nanoseconds);
            }
            CHECK(!f.scheduler.set_shared_memory_files(f.alternative));
            CHECK(!f.scheduler.allocate_description({.readable = true, .native_shared_file = handle}));
            CHECK(!f.scheduler.allocate_description({.readable = true, .console = true, .native_shared_file = handle}));
            CHECK(f.service.fcntl(fd, posix::f_GETFD, 0).value() == posix::fd_CLOEXEC);
            CHECK(f.service.fcntl(fd, posix::f_GETFL, 0).value() == posix::o_RDWR);
            CHECK(f.service.ftruncate(fd, 8192));
            CHECK(
                f.service.fstat(fd).value().blocks == 16
                && f.service.fstat(fd).value().attributes.inode == empty.attributes.inode
            );
            CHECK(f.service.set_identity(99, 98));
            CHECK(f.service.fstat(fd).value().uid == 1200 && f.service.fstat(fd).value().gid == 1300);
            const auto duplicate = f.service.duplicate(fd).value();
            CHECK(f.handle(duplicate) == handle && f.store.ledger().files == 1);
            CHECK(f.service.fcntl(duplicate, posix::f_GETFD, 0).value() == 0);
            CHECK(f.service.write(fd, bytes("abcdef")).value() == 6);
            CHECK(f.service.seek(duplicate, 0, posix::SeekWhence::current).value() == 6);
            CHECK(f.service.pwrite(duplicate, bytes("XY"), 2).value() == 2);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 6);
            std::array<std::byte, 6> output{};
            CHECK(f.service.pread(fd, output, 0).value() == 6 && std::memcmp(output.data(), "abXYef", 6) == 0);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::set));
            CHECK(f.service.read(duplicate, output).value() == 6);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 6);
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 2 | 16).status().code() == StatusCode::unsupported);
            CHECK(f.service.fcntl(fd, posix::f_GET_SEALS, 0).value() == 0);
            CHECK(f.service.fcntl(duplicate, posix::f_ADD_SEALS, 6));
            CHECK(f.service.fcntl(fd, posix::f_GET_SEALS, 0).value() == 6);
            CHECK(f.service.ftruncate(fd, 4096).code() == StatusCode::permission);
            CHECK(f.service.ftruncate(fd, 12288).code() == StatusCode::permission);
            CHECK(f.service.ftruncate(fd, 8192));
            const auto frame = f.store.page(handle, 0).value();
            CHECK(f.store.retain_alias(frame));
            reinterpret_cast<std::byte*>(frame.address)[0] = std::byte{'Z'};
            CHECK(f.service.pread(duplicate, output, 0).value() == output.size() && output[0] == std::byte{'Z'});
            CHECK(f.service.pwrite(fd, bytes("Q"), 0).value() == 1 && reinterpret_cast<char*>(frame.address)[0] == 'Q');
            CHECK(f.service.fsync(fd).code() == StatusCode::unsupported);
            CHECK(f.service.close(fd) && f.store.info(handle).value().description);
            // Closing one slot leaves the duplicate's OFD and alias live, but the
            // retired descriptor must report EBADF independently of the command.
            for (const u32 command :
                 {posix::f_GETFD,
                  posix::f_SETFD,
                  posix::f_GETFL,
                  posix::f_SETFL,
                  posix::f_GET_SEALS,
                  posix::f_ADD_SEALS,
                  posix::f_DUPFD,
                  ~u32{0}})
            {
                CHECK(f.service.fcntl(fd, command, 0).status().code() == StatusCode::bad_descriptor);
            }
            CHECK(f.service.fcntl(duplicate, posix::f_GETFD, 0).value() == 0);
            CHECK(f.service.fcntl(duplicate, posix::f_GET_SEALS, 0).value() == 6);
            CHECK(f.service.close(duplicate) && !f.store.info(handle).value().description);
            for (const posix::Fd invalid : {posix::Fd{-1}, static_cast<posix::Fd>(posix::max_open_files), duplicate})
            {
                CHECK(f.service.fcntl(invalid, posix::f_GETFD, 0).status().code() == StatusCode::bad_descriptor);
            }
            CHECK(!f.scheduler.set_shared_memory_files(f.alternative));
            CHECK(f.store.release_alias(frame));
            CHECK(f.scheduler.set_shared_memory_files(f.alternative));
            CHECK(f.scheduler.set_shared_memory_files(f.store));
        }
    );
    test(
        [](Fixture& f)
        {
            const auto fd = f.file();
            CHECK(f.service.ftruncate(fd, 4096));
            const posix::IoVector vectors[]{
                {reinterpret_cast<uptr>("first"), 5},
                {reinterpret_cast<uptr>("second"), 6}
            };
            CHECK(f.service.writev(fd, vectors).value() == 11);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::set));
            std::array<char, 5> first{};
            std::array<char, 6> second{};
            const posix::IoVector outputs[]{
                {reinterpret_cast<uptr>(first.data()), first.size()},
                {reinterpret_cast<uptr>(second.data()), second.size()}
            };
            CHECK(f.service.readv(fd, outputs).value() == 11);
            CHECK(std::memcmp(first.data(), "first", 5) == 0 && std::memcmp(second.data(), "second", 6) == 0);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::set));
            const posix::IoVector malformed[]{{reinterpret_cast<uptr>("bad"), 3}, {0, 1}};
            CHECK(!f.service.writev(fd, malformed));
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 0);
            const posix::IoVector wrapping[]{{reinterpret_cast<uptr>(first.data()), 1}, {~uptr{0} - 1, 3}};
            CHECK(!f.service.readv(fd, wrapping));
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 0 && first[0] == 'f');
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 6));
            CHECK(f.service.fcntl(fd, posix::f_SETFL, posix::o_APPEND));
            CHECK(f.service.write(fd, {}).value() == 0);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 0);
            CHECK(f.service.pwrite_with_policy<posix::PositionedWritePolicy::linux_append>(fd, {}, 0, 0).value() == 0);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 0);
            CHECK(f.service.fcntl(fd, posix::f_SETFL, 0));
            CHECK(f.service.pwrite(fd, bytes("tail"), 4095).value() == 1);
            CHECK(f.service.pwrite(fd, bytes("x"), 4096).status().code() == StatusCode::permission);
            CHECK(f.service.pread(fd, {reinterpret_cast<std::byte*>(first.data()), first.size()}, 4096).value() == 0);
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 1));
            CHECK(f.service.fcntl(fd, posix::f_ADD_SEALS, 0).status().code() == StatusCode::permission);
        }
    );
    test<LargeFixture>(
        [](LargeFixture& f)
        {
            // The object table grows with the files: a process runs out of
            // descriptors first, and a closed file's descriptor and slot return.
            std::array<posix::Fd, sched::max_process_fds> fds{};
            usize count{};
            while (f.service.open_file_count() < sched::max_process_fds)
            {
                fds[count++] = f.file();
            }
            CHECK(f.service.memfd_create("one more", 2).status().code() == StatusCode::process_file_limit);
            CHECK(f.store.ledger().files == count && f.service.open_file_count() == count + 3);
            CHECK(f.handle(fds[0]) != f.handle(fds[1]));
            CHECK(f.service.close(fds[0]) && f.store.ledger().files == count - 1);
            CHECK(f.file() == fds[0] && f.store.ledger().files == count);
        }
    );
    test(
        [](Fixture& f)
        {
            const auto parent = f.scheduler.create_user_process(
                "shared-file-fork",
                arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
            );
            CHECK(parent && f.service.activate(parent.value()));
            CHECK(f.service.set_identity(1400, 1500));
            const auto fd = f.file();
            const auto handle = f.handle(fd);
            CHECK(f.service.ftruncate(fd, 4096));
            CHECK(f.service.write(fd, bytes("parent child")).value() == 12);
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::set));
            const auto inode = f.service.fstat(fd).value().attributes.inode;
            const auto child = f.service.fork();
            CHECK(child);
            CHECK(f.store.ledger().files == 1 && f.pool.user_count() == 1);
            CHECK(f.service.activate(child.value()) && f.handle(fd) == handle);
            CHECK(f.service.fstat(fd).value().attributes.inode == inode && f.service.fstat(fd).value().uid == 1400);
            std::array<std::byte, 6> output{};
            CHECK(f.service.read(fd, output).value() == 6 && std::memcmp(output.data(), "parent", 6) == 0);
            CHECK(f.service.activate(parent.value()));
            CHECK(f.service.seek(fd, 0, posix::SeekWhence::current).value() == 6);
            CHECK(f.service.close(fd) && f.store.info(handle).value().description);
            CHECK(f.service.activate(child.value()));
            CHECK(f.service.read(fd, output).value() == 6 && std::memcmp(output.data(), " child", 6) == 0);
            CHECK(f.service.close(fd) && !f.store.valid(handle));
            CHECK(f.service.activate(parent.value()));
        }
    );
    test<LargeFixture>(
        [](LargeFixture& f)
        {
            const auto fd = f.file();
            while (f.service.duplicate(fd))
            {
            }
            CHECK(f.service.open_file_count() == posix::max_open_files);
            CHECK(f.service.memfd_create("fd full", 2).status().code() == StatusCode::process_file_limit);
            CHECK(f.store.ledger().files == 1 && !f.pool.user_count());
        }
    );
    test(
        [](Fixture& f)
        {
            std::array<u16, sched::max_open_descriptions> held{};
            usize count{};
            for (;;)
            {
                auto allocated = f.scheduler.allocate_description({.console = true});
                if (!allocated)
                {
                    break;
                }
                held[count++] = allocated.value();
                CHECK(f.scheduler.retain_description(allocated.value()));
            }
            CHECK(f.service.memfd_create("OFD full", 2).status().code() == StatusCode::system_file_limit);
            CHECK(!f.store.ledger().files && !f.store.ledger().reserved_cells && f.service.open_file_count() == 3);
            while (count)
            {
                CHECK(f.scheduler.release_description(held[--count]));
            }
            const auto fd = f.file();
            CHECK(f.service.close(fd));
        }
    );
    std::printf("PASS shared file POSIX ownership: checks=%zu hosted=1 actual_native_alias=0 guest=0\n", checks);
}
