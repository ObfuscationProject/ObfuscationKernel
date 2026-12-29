#pragma once

#include "../../src/fs/path_metrics.hpp"
#include "ok/memory/physical_map.hpp"
#include "ok/sched/process.hpp"

#include <memory>
#include <set>
#include <string>

// File traffic of script_interpreter() and load() for a single small
// PT_LOAD covering the file. No address space or guest CPU.
void start_reads(posix::PosixService& service)
{
    for (bool script : {true, false})
    {
        auto resolved = service.resolve_node(posix::at_FDCWD, "/bin/demo");
        CHECK(resolved);
        auto* node = resolved.value().node();
        auto info = node->query_metadata();
        CHECK(info && info.value().size == 512 && (info.value().mode & 0111));
        auto prefix = node->read(0, script ? 256 : 512);
        CHECK(prefix && prefix.value().data[0] == std::byte{0x7f});
        if (!script)
        {
            auto image = sched::ElfLoader{}.load_prefix(
                {prefix.value().data.data(), prefix.value().size},
                info.value().size,
                arch::Architecture::x86_64
            );
            CHECK(image && image.value().static_executable && image.value().load_segments == 1);
            for (const auto& load : image.value().segments)
            {
                auto segment = node->read(load.file_offset, load.file_size);
                CHECK(segment && segment.value().size == load.file_size);
            }
        }
        CHECK(resolved.value().release());
    }
}

// Leave the allocator below its low watermark until housekeeping runs.
void pressure(fs::Ext4FileSystem& volume, memory::MemoryManager& manager)
{
    auto& frames = manager.frames();
    const auto before = frames.free_frames();
    auto cached = volume.durable_report().cached_pages;
    CHECK(cached > 1);
    std::vector<memory::PhysicalFrame> held;
    while (frames.free_frames() > frames.total_frames() / 64)
    {
        auto frame = frames.allocate();
        CHECK(frame);
        held.push_back(frame.value());
    }
    CHECK(volume.commit_due(1));
    for (auto frame : held)
    {
        CHECK(frames.release(frame));
    }
    CHECK(volume.durable_report().cached_pages == 1);
    CHECK(frames.free_frames() >= before + cached - 1);
    std::printf(
        "pressure released %u charged pages, %zu frames including index storage\n",
        cached - 1,
        frames.free_frames() - before
    );
}

void cache_contract(Disk& disk, fs::Ext4FileSystem& volume, memory::MemoryManager& manager, fs::VirtualFileSystem& vfs)
{
    auto* root = volume.root();
    disk.disarm();
    CHECK(root->query_metadata());
    // Fail directory allocation after staging its inode, then retry it.
    const auto descriptor = [&](usize offset)
    {
        u32 block{};
        for (usize i = 0; i < 4; ++i)
        {
            block |= std::to_integer<u32>(disk.bytes[4096 + offset + i]) << (8 * i);
        }
        CHECK(block && block < disk.bytes.size() / 4096);
        return block * 4096;
    };
    for (usize offset : {4u, 0u})
    {
        auto& bitmap = disk.bytes[descriptor(offset) + 32];
        bitmap ^= std::byte{1};
        CHECK(root->create("bad", fs::NodeType::directory).code() == StatusCode::io_error);
        bitmap ^= std::byte{1};
        CHECK(!volume.durable_report().staged_blocks && !vfs.lookup("/bad"));
    }
    fs::path_metrics = {};
    CHECK(volume.durable_report().aborted_operations && root->create("bad", fs::NodeType::directory));
    CHECK(fs::path_metrics.directory_searches == 1 && fs::path_metrics.directory_blocks == 1);
    fs::path_metrics = {};
    CHECK(root->remove("bad", true) && volume.sync());
    // Check the child once for emptiness and search the parent once.
    CHECK(fs::path_metrics.directory_searches == 1 && fs::path_metrics.directory_blocks == 2);

    fs::path_metrics = {};
    CHECK(root->create("small", fs::NodeType::regular));
    CHECK(fs::path_metrics.directory_searches == 1 && fs::path_metrics.directory_blocks == 1);
    auto* small = root->lookup("small");
    CHECK(small && small->write(0, bytes("x")) && volume.sync());
    CHECK(small->write(0, bytes("y")));
    fs::path_metrics = {};
    CHECK(small->write(0, bytes("z")) && !fs::path_metrics.undo_images);
    CHECK(volume.sync() && !volume.durable_report().dirty_pages);
    CHECK(fs::path_metrics.writeback_visits < 160 && fs::path_metrics.writeback_maps == 1);
    CHECK(!fs::path_metrics.log_copies);
    fs::path_metrics = {};
    CHECK(root->remove("small", false) && volume.sync());
    CHECK(fs::path_metrics.directory_searches == 1 && fs::path_metrics.directory_blocks == 1);

    CHECK(vfs.create("/sparse", fs::NodeType::regular));
    auto sparse = vfs.resolve({}, "/sparse");
    CHECK(sparse);
    auto* node = sparse.value().node();
    for (usize i = 0; i < 6; ++i)
    {
        CHECK(node->write(i * 8192, bytes("x")));
    }
    CHECK(volume.sync());
    // Different holes miss the file page cache but share an extent leaf.
    disk.arm();
    CHECK(node->read(4096, 1) && disk.trace.size() >= 2);
    disk.arm();
    fs::path_metrics = {};
    CHECK(node->read(12288, 1) && disk.trace.empty() && fs::path_metrics.hits >= 2);
    disk.disarm();
    CHECK(sparse.value().release() && vfs.unlink("/sparse") && volume.sync());
    CHECK(vfs.create("/change", fs::NodeType::regular));
    CHECK(volume.durable_report().staged_blocks);
    CHECK(vfs.lookup("/change"));
    CHECK(vfs.rename("/change", "/changed"));
    CHECK(!vfs.lookup("/change") && vfs.lookup("/changed"));
    CHECK(volume.sync() && !vfs.lookup("/change") && vfs.lookup("/changed"));
    CHECK(vfs.unlink("/changed") && volume.sync() && !vfs.lookup("/changed"));
    for (int i = 0; i < 20; ++i)
    {
        CHECK(vfs.create("/dir" + std::to_string(i), fs::NodeType::directory));
    }
    CHECK(volume.sync());
    fs::path_metrics = {};
    for (int i = 0; i < 20; ++i)
    {
        CHECK(!vfs.lookup("/dir" + std::to_string(i) + "/none"));
    }
    CHECK(
        fs::path_metrics.evictions && volume.durable_report().cached_pages == 1 + manager.frames().total_frames() / 1024
    );
    std::printf(
        "peak metadata pages=%u evictions=%u\n",
        volume.durable_report().cached_pages - 1,
        fs::path_metrics.evictions
    );

    // Host threads stand in for distinct gate owners.
    auto reader = [&]
    {
        smp::ScopedHostedCpu cpu(1);
        for (int i = 0; i < 128; ++i)
        {
            auto child = root->lookup_child_retained("run");
            CHECK(child && child.value()->query_metadata() && child.value()->release());
        }
    };
    std::thread peer(reader);
    for (int i = 0; i < 32; ++i)
    {
        CHECK(root->create("race", fs::NodeType::regular));
        CHECK(root->remove("race", false));
    }
    peer.join();
    CHECK(volume.sync());
    auto covered = root->lookup_child_retained("run");
    CHECK(covered);
    auto info = covered.value()->query_metadata();
    CHECK(info && info.value().attributes.inode <= 16);
    pressure(volume, manager);
    disk.arm();
    auto child = root->lookup_child_retained("bin");
    CHECK(child && child.value()->release() && disk.trace.size() == 2);
    const usize table = disk.trace[0].first * 512;
    const usize directory = disk.trace[1].first * 512;
    pressure(volume, manager);
    // Warming inode 2 must not certify the covered inode in the same block.
    auto& bad = disk.bytes[table + (info.value().attributes.inode - 1) * 256 + 4];
    bad ^= std::byte{1};
    disk.arm();
    CHECK(root->query_metadata());
    CHECK(covered.value()->query_metadata().status().code() == StatusCode::io_error);
    CHECK(disk.trace.size() == 1);
    bad ^= std::byte{1};
    CHECK(covered.value()->query_metadata() && disk.trace.size() == 2 && covered.value()->release());
    disk.bytes[directory + 4095] ^= std::byte{1};
    CHECK(root->lookup_child_retained("bin").status().code() == StatusCode::io_error);
    disk.bytes[directory + 4095] ^= std::byte{1};
    disk.arm();
    child = root->lookup_child_retained("bin");
    CHECK(child && child.value()->release() && disk.trace.size() == 1);
    pressure(volume, manager);
    disk.arm(2);
    CHECK(root->lookup_child_retained("bin").status().code() == StatusCode::io_error && disk.triggered);
    CHECK(volume.durable_report().cached_pages == 1 && !volume.sync());
}

void path_walks(const Bytes& image, bool mounted)
{
    if (mounted)
    {
        testing::ext4_clock::set({{1700000111, 123456789}, {0, 1}, 1, time::RealtimeOrigin::administrator_software});
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, {true, fs::Ext4TimestampPolicy::maintained}));
        fs::path_metrics = {};
        auto metadata = volume->root()->query_metadata();
        CHECK(metadata && metadata.value().attributes.access.source == fs::TimestampSource::maintained_ext4);
        CHECK(fs::path_metrics.time_decodes == 1);
        testing::ext4_clock::reset();
    }
    alignas(4096) static std::array<std::byte, 64 * 1024 * 1024> ram;
    memory::MemoryManager manager;
    memory::PhysicalMemoryMap map;
    CHECK(
        map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable}, memory::MapSource::fdt)
    );
    CHECK(map.normalize(4096) && manager.initialize(map, 4096) && manager.initialize_objects());
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    auto tree = std::make_unique<fs::VirtualFileSystem>();
    auto& vfs = *tree;
    auto scheduler = std::make_unique<sched::Scheduler>();
    driver::ConsoleDriver console;
    posix::PosixService service;
    if (mounted)
    {
        fs::Ext4MountOptions options{true, fs::Ext4TimestampPolicy::unqualified};
        options.page_memory = &manager;
        options.cache_pages = 256;
        CHECK(volume->mount(disk, options));
        CHECK(vfs.mount("/", *volume->root()));
    }
    CHECK(console.start() && service.initialize(vfs, console, *scheduler));
    auto pid = scheduler->create_user_process(
        "walks",
        arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
    );
    CHECK(pid && service.activate(pid.value()) && service.set_identity(0, 0));
    auto mkdir = [&](std::string_view path) { CHECK(vfs.create(path, fs::NodeType::directory)); };
    for (auto path : {"/run", "/dev", "/sys", "/proc", "/dev/shm"})
    {
        if (!vfs.lookup(path))
        {
            mkdir(path);
        }
        CHECK(vfs.mount_ram_owned(path, 0755, 0, 0));
    }
    mkdir("/run/wp10-42");
    for (int i = 0; i < 4; ++i)
    {
        auto path = "/run/wp10-42/d" + std::to_string(i);
        mkdir(path);
        for (int j = 0; j < 12; ++j)
        {
            mkdir(path + "/entry" + std::to_string(j));
        }
    }
    auto dir = service.open("/run/wp10-42/d0", posix::o_DIRECTORY);
    CHECK(dir);
    if (mounted)
    {
        for (auto path : {"/a", "/a/b", "/a/b/c", "/a/b/c/d", "/a/b/c/d/e", "/bin"})
        {
            mkdir(path);
        }
        CHECK(vfs.create("/a/b/c/d/e/file", fs::NodeType::regular));
        auto fd = service.open("/bin/demo", posix::o_CREAT | posix::o_WRONLY, 0755);
        CHECK(fd);
        std::array<std::byte, 512> elf{};
        std::memcpy(elf.data(), "\177ELF\2\1\1", 7);
        auto put = [&](usize offset, u32 value)
        {
            for (usize i = 0; i < 4; ++i)
            {
                elf[offset + i] = std::byte(value >> (8 * i));
            }
        };
        put(16, 2 | (62 << 16));
        put(20, 1);
        put(24, 0x40000080);
        put(32, 64);
        put(52, 64 | (56 << 16));
        put(56, 1);
        put(64, 1);
        put(68, 5);
        put(80, 0x40000000);
        put(96, 512);
        put(104, 512);
        put(112, 4096);
        elf[128] = std::byte{0xc3};
        CHECK(service.write(fd.value(), elf) && service.close(fd.value()));
        CHECK(volume->sync());
        CHECK(volume->root()->query_metadata());
        pressure(*volume, manager);
    }
    std::set<u64> blocks;
    auto count = [&]
    {
        for (auto event : disk.trace)
        {
            CHECK(event.kind == 'r' && event.bytes == 4096 && event.first % 8 == 0);
            blocks.insert(event.first / 8);
        }
        return disk.trace.size();
    };
    for (bool relative : {false, true})
    {
        const auto base = relative ? dir.value() : posix::at_FDCWD;
        const auto file = relative ? "file0" : "/run/wp10-42/d0/file0";
        const auto move = relative ? "move0" : "/run/wp10-42/d0/move0";
        for (int round = 0; round < 2; ++round)
        {
            blocks.clear();
            fs::path_metrics = {};
            disk.arm();
            auto fd = service.openat(base, file, posix::o_CREAT | posix::o_EXCL | posix::o_WRONLY, 0600);
            CHECK(fd);
            auto open = count();
            disk.arm();
            CHECK(service.close(fd.value()));
            CHECK(count() == 0);
            disk.arm();
            CHECK(service.renameat(base, file, base, move));
            auto rename = count();
            disk.arm();
            CHECK(service.unlinkat(base, move));
            auto unlink = count();
            if (!round)
            {
                if (mounted && !relative)
                {
                    CHECK(open == 2 && !rename && !unlink);
                }
                continue;
            }
            auto m = fs::path_metrics;
            std::printf(
                "%s %s open=%zu close=0 rename=%zu unlink=%zu sectors=%zu unique=%zu walks=%u searches=%u crossings=%u "
                "sweeps=%u parents=%u provider=%u\n",
                mounted ? "ext4" : "RAM",
                relative ? "relative" : "absolute",
                open,
                rename,
                unlink,
                8 * (open + rename + unlink),
                blocks.size(),
                m.walks,
                m.searches,
                m.crossings,
                m.sweeps,
                m.parents,
                m.operations
            );
            CHECK(!m.duplicate_slots && m.description_slots == 1);
            CHECK(!m.detached_slots); // An empty ready set needs no walk of the node table.
            CHECK(m.clears == 1 && m.nodes == 1 && !m.buffers);
            const bool prefix = mounted && !relative;
            std::printf(
                "metadata=%u hits=%u evictions=%u crc=%u pages=%u\n",
                m.metadata,
                m.hits,
                m.evictions,
                m.crc_bytes,
                volume->durable_report().cached_pages
            );
            CHECK(!open && !rename && !unlink);
            CHECK(m.metadata == (prefix ? 12 : 0) && m.hits == m.metadata && !m.crc_bytes);
            CHECK(m.searches == (relative ? 3 : 12) && m.crossings == (relative ? 0 : 3));
            CHECK(m.walks == 3 && !m.sweeps && !m.parents && m.operations == (prefix ? 9 : 0));
        }
    }
    CHECK(vfs.create("/run/x", fs::NodeType::regular));
    CHECK(vfs.create("/run/y", fs::NodeType::regular));
    fs::path_metrics = {};
    CHECK(service.rename("/run/x", "/run/y") && service.unlink("/run/y"));
    CHECK(!fs::path_metrics.sweeps);
    auto other = service.open("/run/wp10-42/d1", posix::o_DIRECTORY);
    CHECK(other);
    CHECK(vfs.create("/run/wp10-42/d0/a", fs::NodeType::regular));
    fs::path_metrics = {};
    CHECK(service.renameat(dir.value(), "a", other.value(), "b"));
    CHECK(fs::path_metrics.walks == 2);
    fs::path_metrics = {};
    CHECK(service.renameat(other.value(), "b", other.value(), "longer"));
    CHECK(fs::path_metrics.walks == 1);
    CHECK(service.renameat(other.value(), "longer", other.value(), "x/").code() == StatusCode::not_directory);
    CHECK(service.unlinkat(other.value(), "longer") && service.close(other.value()));
    CHECK(service.close(dir.value()));
    if (!mounted)
    {
        return;
    }
    for (int round = 0; round < 2; ++round)
    {
        disk.arm();
        fs::path_metrics = {};
        auto file = service.open("/a/b/c/d/e/file", posix::o_RDONLY);
        CHECK(file && service.close(file.value()));
        auto deep = count();
        CHECK(!fs::path_metrics.detached_slots);
        CHECK(fs::path_metrics.node_locks == 6 && fs::path_metrics.directory_searches == 6);
        if (round)
        {
            const auto& open = fs::path_metrics;
            CHECK(open.hits == 25 && !open.crc_bytes && open.cache_bytes == 19 * 256 + 6 * 4096);
            std::printf(
                "ext4 open depth=6 hits=%u copied=%u detached=%u\n",
                open.hits,
                open.cache_bytes,
                open.detached_slots
            );
        }
        disk.arm();
        start_reads(service);
        auto start = count();
        auto m = fs::path_metrics;
        std::printf(
            "metadata=%u hits=%u evictions=%u crc=%u pages=%u\n",
            m.metadata,
            m.hits,
            m.evictions,
            m.crc_bytes,
            volume->durable_report().cached_pages
        );
        if (round)
        {
            CHECK(!deep && !start && m.hits == 46 && !m.crc_bytes);
        }
        std::printf("round=%d deep=%zu start=%zu\n", round, deep, start);
    }
    cache_contract(disk, *volume, manager, vfs);
}
