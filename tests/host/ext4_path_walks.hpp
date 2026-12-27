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

void path_walks(const Bytes& image, bool mounted)
{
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
            const bool prefix = mounted && !relative;
            CHECK(open == (prefix ? 4 : 0) && rename == (prefix ? 4 : 0) && unlink == (prefix ? 4 : 0));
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
        auto file = service.open("/a/b/c/d/e/file", posix::o_RDONLY);
        CHECK(file && service.close(file.value()));
        auto deep = count();
        disk.arm();
        start_reads(service);
        auto start = count();
        CHECK(deep == 25 && start == 21);
        std::printf("round=%d deep=%zu start=%zu\n", round, deep, start);
    }
}
