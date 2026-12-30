// The native VM mock supplies translations. The filesystem, journal and
// file pages are real kernel code over a hosted block image.
#include "ok/core/shutdown.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/memory/physical_map.hpp"

#include <chrono>
#include <cstring>
#include <string>

class MappingDisk final
    : public driver::BlockDevice
    , public driver::BlockSubmission
{
public:
    std::FILE* image{};
    bool fail{};
    usize flushes{};
    std::span<const std::byte> watched{};
    usize flushes_at_write{};
    usize descriptor_reads{};
    u64 descriptor_sector{8};
    bool pending_recovery{};
    bool recovery{};
    bool fail_recovery{};
    sched::ProcessResources* owner{};
    fs::Node* node{};
    uptr address{};

    bool pending{}, delayed{};
    bool starting{};
    std::span<const driver::BlockWrite> batch{};

    driver::BlockDevice& device() override
    {
        return *this;
    }

    Status submit_writes(std::span<const driver::BlockWrite> writes) override
    {
        CHECK(!pending && (!starting || fs::mapped::gate.owned_by_current_cpu()));
        batch = writes;
        pending = delayed = true;
        return {};
    }

    Status submit_flush() override
    {
        return submit_writes({});
    }

    Result<bool> poll() override
    {
        CHECK(pending);
        if (std::exchange(delayed, false))
        {
            return false;
        }
        pending = false;
        const auto writes = std::exchange(batch, {});
        if (writes.empty())
        {
            CHECK(flush());
        }
        for (const auto& write : writes)
        {
            CHECK(write_blocks(write.first_block, write.bytes));
        }
        return true;
    }

    driver::BlockGeometry geometry() const override
    {
        return {32 * 1024 * 1024 / 512, 512, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> data) override
    {
        descriptor_reads += first == descriptor_sector;
        CHECK(!std::fseek(image, first * 512, SEEK_SET));
        CHECK(std::fread(data.data(), 1, data.size(), image) == data.size());
        return {};
    }

    Status write_blocks(u64 first, std::span<const std::byte> data) override
    {
        if (first == 2 && data.size() == 1024)
        {
            pending_recovery = (std::to_integer<u8>(data[96]) & 4) != 0;
            if (pending_recovery && fail_recovery)
            {
                return Status::io_error("injected recovery flag failure");
            }
        }
        if (fail)
        {
            return Status::io_error("injected mapped write failure");
        }
        if (auto* process = std::exchange(owner, nullptr))
        {
            CHECK(!process->mm.owned_by_current_cpu());
            CHECK(node->sync().code() == StatusCode::busy);
            const smp::ScopedHostedCpu other(1);
            hw::Trap fault{};
            fault.kind = hw::TrapKind::page_fault;
            fault.fault_address = address;
            CHECK(native::resolve_user_fault(*process, fault, process->mm.translation_sequence.load()));
            auto* page = mock::page(process->native_space, address);
            CHECK(page && (page->flags & hw::page_write));
            reinterpret_cast<std::byte*>(page->physical_address)[3] = std::byte{53};
            CHECK(!smp::lock_violation_count(1));
        }
        CHECK(!std::fseek(image, first * 512, SEEK_SET));
        CHECK(std::fwrite(data.data(), 1, data.size(), image) == data.size());
        if (!watched.empty() && watched.size() == data.size() && !std::memcmp(watched.data(), data.data(), data.size()))
        {
            watched = {};
            flushes_at_write = flushes;
        }
        return {};
    }

    Status flush() override
    {
        ++flushes;
        CHECK(!std::fflush(image));
        recovery = pending_recovery;
        return {};
    }
};

static std::string console;

extern "C" void ok_platform_console_write_char(char value)
{
    console += value;
}

// Fills the volume; every page of the file names its own index.
static usize fill(fs::Node& file, usize end)
{
    for (;; end += hw::page_size)
    {
        std::array<std::byte, hw::page_size> block{};
        block.front() = block.back() = std::byte(end / hw::page_size % 251 + 1);
        if (const auto status = file.write(end, block); !status)
        {
            CHECK(status.code() == StatusCode::no_space && end >= 2 * hw::page_size);
            return end;
        }
    }
}

// What the kernel's shutdown adapter and the OS storage owner do, over the
// real coordinator: frames still owned refuse, and so does an open volume.
struct ShutdownModel
{
    fs::Ext4FileSystem& volume;
    fs::VirtualFileSystem& vfs;
    fs::VfsMountHandle mount;
    sched::ProcessResources& resources;
    bool data_lost{};

    Status preflight(SystemPowerAction)
    {
        return {};
    }

    Status check_commit(ShutdownOwner)
    {
        return {};
    }

    Status check_outer_boundary()
    {
        return {};
    }

    Status close_admission()
    {
        return {};
    }

    Status stop_producers()
    {
        return {};
    }

    Status retire_native()
    {
        native::release_address_space(resources);
        return {};
    }

    Status drain_resources()
    {
        if (auto status = native::shutdown_mapped_files(data_lost); !status)
        {
            return status;
        }
        return mock::used_frames() ? Status::busy("native frames leaked") : Status{};
    }

    Status seal_storage()
    {
        if (auto status = vfs.detach(mount); !status)
        {
            return status;
        }
        if (auto status = volume.freeze_clean(); !status)
        {
            return status;
        }
        return volume.durable_report().frozen ? Status{} : Status::fault("volume still takes writes");
    }
};

// The next start after a shutdown that lost data: recovery, then the files.
static int next_start(MappingDisk& device)
{
    static fs::Ext4FileSystem volume;
    CHECK(volume.mount(device, true));
    auto* other = volume.root()->lookup_child_retained("other").value();
    const auto end = other->query_metadata().value().size;
    CHECK(end >= 2 * hw::page_size);
    for (usize at = 0; at < end; at += hw::page_size)
    {
        const auto expected = std::byte(at / hw::page_size % 251 + 1);
        CHECK(other->read(at, 1).value().data[0] == (at ? expected : std::byte{71}));
        CHECK(other->read(at + hw::page_size - 1, 1).value().data[0] == expected);
    }
    auto* db = volume.root()->lookup_child_retained("db").value();
    CHECK(db->query_metadata().value().size == 2 * hw::page_size + 7);
    CHECK(db->read(hw::page_size + 1, 1).value().data[0] == std::byte{});
    CHECK(other->release() && db->release() && volume.freeze_clean());
    CHECK(volume.durable_report().frozen && !volume.durable_report().data_lost);
    CHECK(!std::fclose(device.image));
    std::puts("PASS recovery after a shutdown on a full volume");
    return 0;
}

int main(int argc, char** argv)
{
    CHECK(argc == 2 || argc == 3);
    if (argc == 3 && std::string_view(argv[2]) == "next-start")
    {
        MappingDisk device;
        device.image = std::fopen(argv[1], "r+b");
        CHECK(device.image);
        return next_start(device);
    }
    CHECK(native::check_mapped_dirty_queue());
    constexpr auto size = hw::page_size;
    alignas(4096) static std::array<std::byte, 512 * size> ram;
    memory::PhysicalMemoryMap map;
    CHECK(
        map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable}, memory::MapSource::fdt)
    );
    CHECK(map.normalize(size));
    static memory::MemoryManager manager;
    CHECK(manager.initialize(map, size) && manager.initialize_objects());
    MappingDisk device;
    device.image = std::fopen(argv[1], "r+b");
    CHECK(device.image);
    static fs::Ext4FileSystem volume;
    fs::Ext4MountOptions options{};
    options.page_memory = &manager;
    options.cache_pages = 4;
    if (argc == 3 && std::string_view(argv[2]) == "tickets")
    {
        options.batch_operations = 1;
        options.submission = &device;
    }
    if (argc == 3 && std::string_view(argv[2]) == "load")
    {
        options.batch_operations = 1;
        options.cache_pages = 300;
    }
    CHECK(volume.mount(device, options));
    static fs::VirtualFileSystem vfs;
    auto root_reference = volume.retain_root();
    CHECK(root_reference);
    auto mount = vfs.mount_owned("/tmp", std::move(root_reference.value()));
    CHECK(mount);
    auto* root = volume.root();
    const std::string_view mode = argc == 3 ? argv[2] : "";
    if (mode == "ahead")
    {
        auto* file = root->create_child_retained("stream", {}).value();
        std::array<std::byte, 3 * size> data{};
        data[2 * size] = std::byte{63};
        CHECK(file && file->write(0, data) && file->sync());
        auto* cache = file->page_cache();
        CHECK(cache && cache->evict_clean() && !cache->lookup(2));
        Fixture fixture;
        auto& r = fixture.resources;
        const auto first = native::native_mmap(r, 0, 2 * size, 1, posix::map_SHARED, 3, 0, file, 0, {}, false);
        CHECK(first && cache->lookup(2) && cache->accounting().uptodate == 3);
        const auto last = native::native_mmap(r, 0, size, 1, posix::map_SHARED, 3, 2 * size, file, 0, {}, false);
        CHECK(last);
        auto* page = mock::page(r.native_space, last.value());
        CHECK(page && *reinterpret_cast<std::byte*>(page->physical_address) == std::byte{63});
        native::release_address_space(r);
        native::drain_mapped_files();
        CHECK(file->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        std::puts("PASS sequential shared mapping fills read ahead on a single-request disk");
        return 0;
    }
    if (mode == "wide")
    {
        // One accepted overwrite covers several pages, whose frames are neighbours of other files' frames.
        auto* file = root->create_child_retained("stream", {}).value();
        auto* other = root->create_child_retained("other", {}).value();
        std::array<std::byte, 3 * size> data{};
        data.fill(std::byte{17});
        CHECK(file && file->write(0, data) && file->sync());
        data.fill(std::byte{34});
        CHECK(other && other->write(0, std::span{data}.first(size)) && other->sync());
        Fixture fixture;
        auto& r = fixture.resources;
        const auto map = [&](fs::Node* node, usize offset)
        {
            const auto at = native::native_mmap(r, 0, size, 1, posix::map_SHARED, 3, offset, node, 0, {}, false);
            CHECK(at);
            return reinterpret_cast<std::byte*>(mock::page(r.native_space, at.value())->physical_address);
        };
        const auto *second = map(file, size), *first = map(file, 0), *victim = map(other, 0);
        std::array<std::byte, 2 * size> in{};
        in.fill(std::byte{119});
        for (const usize length : {size, 2 * size - 100})
        {
            // The pages must be in the cache for the short path.
            std::array<std::byte, size> warm{};
            CHECK(file->read_chunk(0, warm) && file->read_chunk(size, warm));
            in.fill(std::byte(length % 251));
            usize at = 100;
            const auto written = file->write_some(at, std::span{in}.first(length), false);
            CHECK(written && written.value() == length);
            CHECK(first[99] == std::byte{17} && first[100] == in[0] && first[size - 1] == in[0]);
            CHECK(second[0] == in[0] && second[length + 99 - size] == in[0]);
            CHECK(length + 100 == 2 * size || second[length + 100 - size] == std::byte{17});
            CHECK(std::all_of(victim, victim + size, [](std::byte b) { return b == std::byte{34}; }));
            CHECK(file->read(size, 1).value().data[0] == in[0]);
        }
        native::release_address_space(r);
        native::drain_mapped_files();
        CHECK(file->release() && other->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        std::puts("PASS an overwrite of several mapped pages stays inside their frames");
        return 0;
    }
    if (mode == "nodes")
    {
        const fs::ResolveContext ordinary{.credentials = {1000, 1000}, .check_search = true};
        const fs::ResolveContext service{.credentials = {42, 42}, .check_search = true};
        CHECK(root->chmod(0777));
        std::array<std::optional<fs::PathReference>, 320> held{};
        const auto path = [](usize i) { return "/tmp/n" + std::to_string(i); };
        for (usize i = 0; i < held.size(); ++i)
        {
            CHECK(vfs.create(ordinary, path(i), fs::NodeType::regular, 0644, 1000, 1000));
        }
        CHECK(volume.sync());
        memory::ChargeAccount pressure;
        std::array<void*, 512> objects{};
        usize used{};
        while (auto allocation = manager.objects().allocate(size, pressure))
        {
            CHECK(used < objects.size());
            objects[used++] = allocation.value();
        }
        const auto fill_slots = [&](usize start)
        {
            for (usize i = start; i < held.size(); ++i)
            {
                auto found = vfs.resolve(ordinary, path(i));
                if (!found)
                {
                    CHECK(found.status().code() == StatusCode::no_memory);
                    return i;
                }
                held[i].emplace(std::move(found.value()));
            }
            return held.size();
        };
        const auto base = fill_slots(0);
        CHECK(base == 127);
        CHECK(
            vfs.create(ordinary, "/tmp/refused", fs::NodeType::regular, 0600, 1000, 1000).code()
            == StatusCode::no_memory
        );
        CHECK(vfs.resolve(service, "/tmp/refused").status().code() == StatusCode::not_found);
        auto rescue = vfs.resolve(service, path(319));
        CHECK(rescue && vfs.resolve(ordinary, path(0)).value().node() == held[0]->node());
        CHECK(vfs.resolve(ordinary, path(319)).status().code() == StatusCode::no_memory);
        CHECK(held[0]->release());
        auto replacement = vfs.resolve(ordinary, path(base));
        CHECK(replacement && vfs.resolve(ordinary, path(0)).status().code() == StatusCode::no_memory);
        while (used)
        {
            CHECK(manager.objects().release(objects[--used], size, pressure));
        }
        CHECK(vfs.resolve(ordinary, path(319)).value().node() == rescue.value().node());
        held[base].emplace(std::move(replacement.value()));
        const auto limit = fill_slots(base + 1);
        CHECK(limit > 160 && limit < held.size());
        auto* grown = held[limit - 1]->node();
        const std::byte marker{91};
        CHECK(grown->page_cache() && grown->write(0, {&marker, 1}));
        CHECK(held[limit - 1]->release());
        CHECK(vfs.resolve(ordinary, path(0)).status().code() == StatusCode::no_memory);
        CHECK(volume.sync() && grown->page_cache()->pin(0));
        CHECK(vfs.resolve(ordinary, path(0)).status().code() == StatusCode::no_memory);
        CHECK(grown->page_cache()->unpin(0));
        CHECK(vfs.resolve(ordinary, path(0)).value().node() == grown);
        CHECK(vfs.resolve(ordinary, path(limit - 1)).value().node()->read(0, 1).value().data[0] == marker);
        CHECK(rescue.value().release() && vfs.remove(ordinary, path(limit - 2), false));
        CHECK(held[limit - 2]->node()->query_metadata().value().link_count == 0);
        for (auto& file : held)
        {
            CHECK(!file || file->release());
        }
        CHECK(vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        std::printf(
            "PASS ext4 node cache: %zu held under pressure, %zu after growth, reserve and eviction\n",
            base,
            limit
        );
        return 0;
    }
    if (mode == "sockets")
    {
        auto listener = vfs.create_socket({}, "/tmp/live", 0777);
        auto other = vfs.create_socket({}, "/tmp/old", 0777);
        CHECK(listener && other && root->create("dir", fs::NodeType::directory));
        CHECK(vfs.rename("/tmp/live", "/tmp/new"));
        CHECK(!vfs.resolve_socket({}, "/tmp/live"));
        CHECK(vfs.resolve_socket({}, "/tmp/new").value().same_identity(listener.value()));
        CHECK(vfs.rename("/tmp/new", "/tmp/old"));
        CHECK(other.value().get()->query_metadata().value().link_count == 0);
        CHECK(other.value().release() && vfs.rename("/tmp/old", "/tmp/dir/socket"));
        CHECK(vfs.resolve_socket({}, "/tmp/dir/socket").value().same_identity(listener.value()));
        CHECK(root->create("file", fs::NodeType::regular));
        CHECK(vfs.rename("/tmp/dir/socket", "/tmp/file"));
        CHECK(vfs.rename("/tmp/file", "/tmp/dir").code() == StatusCode::is_directory);
        CHECK(vfs.resolve_socket({}, "/tmp/file").value().same_identity(listener.value()));
        CHECK(listener.value().release() && vfs.detach(mount.value()) && volume.freeze_clean());
        static fs::Ext4FileSystem reopened;
        CHECK(reopened.mount(device, false));
        CHECK(reopened.root()->lookup("file")->metadata().type == fs::NodeType::socket);
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        std::puts("PASS ext4 socket rename, replacement, retained identity and restart");
        return 0;
    }
    if (mode == "load")
    {
        using Clock = std::chrono::steady_clock;
        constexpr usize pages = 256, total = 4096;
        auto* file = root->create_child_retained("load", {}).value();
        CHECK(file && file->truncate(total * size - 17) && file->sync());
        const auto before = volume.durable_report().commits;
        Clock::duration longest_exit{}, longest_pass{};
        usize max_pages{}, locked_pages{};
        for (usize start = 0; start < total; start += pages)
        {
            Fixture fixture;
            auto& r = fixture.resources;
            const auto mapped =
                native::native_mmap(r, 0, pages * size, 3, posix::map_SHARED, 3, start * size, file, 0, {}, true);
            CHECK(mapped);
            for (usize i = 0; i < pages; ++i)
            {
                hw::Trap trap{};
                trap.kind = hw::TrapKind::page_fault;
                trap.fault_address = mapped.value() + i * size;
                CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
                auto* page = mock::page(r.native_space, trap.fault_address);
                CHECK(page && (page->flags & hw::page_write));
                *reinterpret_cast<std::byte*>(page->physical_address) = std::byte((start + i) % 251 + 1);
            }
            {
                const smp::BklGuard kernel;
                const native::SignalHold signals;
                const auto at = Clock::now();
                native::release_address_space(r);
                longest_exit = std::max(longest_exit, Clock::now() - at);
            }
            locked_pages += pages - mock::used_frames();
            for (usize pass = 0; native::mapped_files_pending(); ++pass)
            {
                CHECK(pass < pages);
                const auto left = mock::used_frames();
                const auto at = Clock::now();
                native::drain_mapped_files();
                longest_pass = std::max(longest_pass, Clock::now() - at);
                max_pages = std::max(max_pages, left - mock::used_frames());
            }
            CHECK(!mock::used_frames());
        }
        CHECK(file->sync());
        const auto commits = volume.durable_report().commits - before;
        std::printf(
            "load pages=%zu commits=%llu locked_pages=%zu max_drain_pages=%zu longest_exit_us=%lld "
            "longest_drain_us=%lld\n",
            total,
            static_cast<unsigned long long>(commits),
            locked_pages,
            max_pages,
            static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(longest_exit).count()),
            static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(longest_pass).count())
        );
        std::fflush(stdout);
        CHECK(!locked_pages && max_pages && max_pages <= 32 && commits <= total / 4);
        CHECK(file->query_metadata().value().size == total * size - 17);
        for (usize i = 0; i < total; ++i)
        {
            CHECK(file->read(i * size, 1).value().data[0] == std::byte(i % 251 + 1));
        }
        CHECK(file->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        return 0;
    }
    if (mode == "partial")
    {
        constexpr usize pages = 96;
        auto* file = root->create_child_retained("partial", {}).value();
        CHECK(file && file->truncate(pages * size) && file->sync());
        for (unsigned round = 0; round < 4; ++round)
        {
            Fixture fixture;
            auto& r = fixture.resources;
            const auto mapped = native::native_mmap(r, 0, pages * size, 3, posix::map_SHARED, 3, 0, file, 0, {}, true);
            CHECK(mapped);
            for (usize i = pages; i; --i)
            {
                hw::Trap trap{};
                trap.kind = hw::TrapKind::page_fault;
                trap.fault_address = mapped.value() + (i - 1) * size;
                CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
                auto* page = mock::page(r.native_space, trap.fault_address);
                *reinterpret_cast<std::byte*>(page->physical_address) = std::byte(round + i);
            }
            if (!round)
            {
                mock::fail_remap = true;
                CHECK(volume.commit_due(1));
                mock::fail_remap = false;
                CHECK(native::mapped_files_pending());
                // Store into the last frame of the first run during provider I/O.
                device.owner = &r;
                device.node = file;
                device.address = mapped.value() + 7 * size;
                CHECK(native::native_msync(r, mapped.value(), size, 4).code() == StatusCode::busy);
                auto* dirty = native::disk::find(*file)->dirty;
                CHECK(!device.owner && dirty && dirty->offset == 7 * size && !dirty->dirty_next);
                CHECK(file->sync() && !native::disk::find(*file)->dirty);
                CHECK(file->read(7 * size + 3, 1).value().data[0] == std::byte{53});
                native::release_address_space(r);
                native::drain_mapped_files();
            }
            else
            {
                native::release_address_space(r);
                {
                    const smp::BklGuard kernel;
                    native::drain_mapped_files();
                }
                {
                    const native::SignalHold signals;
                    native::drain_mapped_files();
                }
                CHECK(mock::used_frames() == pages && native::mapped_files_pending());
                if (round == 1)
                {
                    CHECK(volume.commit_due(2));
                }
                else
                {
                    native::drain_mapped_files();
                }
                CHECK(mock::used_frames() == pages - 32 && native::mapped_files_pending());
                if (round == 3)
                {
                    bool lost{};
                    CHECK(native::shutdown_mapped_files(lost) && !lost && !native::mapped_files_pending());
                }
                else
                {
                    CHECK(round == 1 ? file->sync() : volume.sync());
                }
            }
            CHECK(!mock::used_frames() && !volume.durable_report().dirty_pages);
            for (usize i = 0; i < pages; ++i)
            {
                CHECK(file->read(i * size, 1).value().data[0] == std::byte(round + i + 1));
            }
        }
        CHECK(file->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()) && !std::fclose(device.image));
        std::puts("PASS partial mapped drains, one-shot error, msync, fsync, sync and shutdown");
        return 0;
    }
    if (mode == "short" || mode == "fits")
    {
        Fixture fixture;
        auto& r = fixture.resources;
        auto file = root->lookup_child_retained("db");
        CHECK(file);
        auto* db = file.value();
        const auto mapping = native::native_mmap(r, 0, size, 3, posix::map_SHARED, 3, 0, db, 0, {}, true);
        if (mode == "short")
        {
            CHECK(mapping.status().code() == StatusCode::unsupported && !native::disk::find(*db));
        }
        else
        {
            CHECK(mapping);
            hw::Trap trap{};
            trap.kind = hw::TrapKind::page_fault;
            trap.fault_address = mapping.value();
            CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
            auto* page = mock::page(r.native_space, mapping.value());
            CHECK(page && (page->flags & hw::page_write));
            reinterpret_cast<std::byte*>(page->physical_address)[0] = std::byte{91};
            CHECK(native::native_msync(r, mapping.value(), size, 4));
            CHECK(native::native_munmap(r, mapping.value(), size));
            CHECK(db->read(0, 1).value().data[0] == std::byte{91});
        }
        native::release_address_space(r);
        CHECK(db->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!std::fclose(device.image));
        return 0;
    }
    auto* node = root->create_child_retained("db", {}).value();
    CHECK(node && node->page_cache() && node->truncate(size * 2 + 7));
    CHECK(root->link("link", *node));
    auto* linked = root->lookup_child_retained("link").value();
    CHECK(linked == node);
    Fixture fixture;
    auto& r = fixture.resources;
    auto shared = [&](fs::Node* file, usize offset, usize length, u8 access, bool writable)
    { return native::native_mmap(r, 0, length, access, posix::map_SHARED, 3, offset, file, 0, {}, writable); };
    const auto initial = mock::used_frames();
    if (mode == "admission" || mode == "unsupported")
    {
        for (auto name : {"unwritten", "noatime"})
        {
            auto* foreign = root->lookup_child_retained(name).value();
            if (mode == "admission")
            {
                const auto read = shared(foreign, 0, size, 1, true);
                CHECK(read);
                CHECK(shared(foreign, 0, size, 3, true).status().code() == StatusCode::unsupported);
                CHECK(native::native_mprotect(r, read.value(), size, 3).code() == StatusCode::denied);
                CHECK(native::native_munmap(r, read.value(), size));
                if (std::string_view(name) == "unwritten")
                {
                    // The next page is a hole outside the unwritten extent.
                    const auto hole = shared(foreign, size, size, 3, true);
                    CHECK(hole && native::native_munmap(r, hole.value(), size));
                }
            }
            else
            {
                // Model a page admitted before the writer discovered the limitation.
                const fs::mapped::Hold hold;
                auto* file = native::disk::open(*foreign).value();
                auto& page = *native::disk::obtain(*file, 0).value();
                std::memset(native::disk::bytes(page), 'w', 4096);
                native::disk::mark(page);
                const auto synced = foreign->sync();
                if (std::string_view(name) == "unwritten")
                {
                    // The writer initializes the reserved block. The runner reads it back.
                    CHECK(synced && !file->dirty);
                }
                else
                {
                    CHECK(synced.code() == StatusCode::unsupported && file->dirty);
                }
            }
            CHECK(foreign->release());
        }
        native::release_address_space(r);
        bool lost{};
        CHECK(native::shutdown_mapped_files(lost));
        CHECK(lost == (mode == "unsupported") && !mock::used_frames());
        if (lost)
        {
            CHECK(console.find("OK_STORAGE_LOST file=\"unwritten\"") == std::string::npos);
            CHECK(console.find("OK_STORAGE_LOST file=\"noatime\"") != std::string::npos);
        }
        const std::byte byte{1};
        CHECK(node->write(0, {&byte, 1}) && node->sync());
        CHECK(node->release() && linked->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(volume.durable_report().data_lost == lost && !smp::lock_violation_count(smp::current_cpu()));
        CHECK(!std::fclose(device.image));
        return 0;
    }
    CHECK(shared(node, 0, size, 3, false).status().code() == StatusCode::denied);
    r.limits.address_space.current = initial * size;
    CHECK(shared(node, 0, size, 1, true).status().code() == StatusCode::no_memory);
    r.limits.address_space.current = ~u64{0};
    CHECK(!shared(node, 0, native::page_pool.user_capacity_count() * size, 3, true));
    CHECK(!native::disk::find(*node) && mock::used_frames() == initial);
    mock::fail_update = true;
    CHECK(!shared(node, 0, size, 3, true));
    mock::fail_update = false;
    CHECK(mock::used_frames() == initial);
    if (argc == 2)
    {
        auto* many = root->create_child_retained("many", {}).value();
        CHECK(many->truncate(64 * size));
        std::array<uptr, 16> ranges{};
        auto length = [&](usize i) { return (i + 1 == ranges.size() ? 63 : 64) * size; };
        for (usize i = 0; i < ranges.size(); ++i)
        {
            auto range = shared(many, 0, length(i), 3, true);
            CHECK(range);
            ranges[i] = range.value();
        }
        // A failed two-page reservation must give the first slot back.
        CHECK(shared(node, 0, size * 2, 3, true).status().code() == StatusCode::no_memory);
        const auto last = shared(node, 0, size, 3, true).value();
        CHECK(shared(many, 0, size, 3, true).status().code() == StatusCode::no_memory);
        sched::ProcessResources peer;
        CHECK(peer.native_pages.reserve(native::page_pool, 2, true));
        {
            const native::ShmGate::Guard mappings(native::shm_gate);
            const sched::AddressSpaceGate::Hold hold(r.mm);
            for (auto at : {ranges.front(), ranges.front() + size})
            {
                const auto* page = mock::page(r.native_space, at);
                CHECK(page && native::disk::inherit(peer, *page, *native::owned_frame(r.native_pages, *page)));
            }
            peer.native_space = native::create_page_space(peer.native_pages).value();
        }
        const auto before = mock::updates;
        CHECK(many->truncate(0));
        CHECK(mock::updates == before + 2);
        CHECK(mock::page(r.native_space, last));
        CHECK(!mock::page(peer.native_space, ranges.front() + size));
        native::release_address_space(peer);
        for (usize i = 0; i < ranges.size(); ++i)
        {
            CHECK(!mock::page(r.native_space, ranges[i]));
            CHECK(!mock::page(r.native_space, ranges[i] + length(i) - size));
            CHECK(native::native_munmap(r, ranges[i], length(i)));
        }
        CHECK(native::native_munmap(r, last, size));
        CHECK(many->release() && root->remove("many", false));
        CHECK(mock::used_frames() == initial);
    }
    const auto base = shared(node, 0, size * 4, 3, true).value();
    const auto second = shared(linked, size, size, 1, false).value();
    const auto addr = base + size;
    auto record = [&](uptr at) { return mock::page(r.native_space, at); };
    CHECK(record(addr)->physical_address == record(second)->physical_address);
    CHECK(mock::used_frames() == initial + 4 && !record(base + 3 * size));
    CHECK(native::native_mprotect(r, second, size, 3).code() == StatusCode::denied);
    CHECK(native::resolve_shm_fault(r, base + 3 * size) == native::ModuleFaultResult::bus_error);
    auto put = [&](uptr at, unsigned char value)
    {
        hw::Trap trap{};
        trap.kind = hw::TrapKind::page_fault;
        trap.fault_address = at;
        CHECK(!hw::user_range(r.native_space, at, 1, true));
        CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
        CHECK(hw::user_range(r.native_space, at, 1, true));
        reinterpret_cast<std::byte*>(record(at & ~(size - 1))->physical_address)[at % size] = std::byte(value);
    };
    auto* data = reinterpret_cast<std::byte*>(record(addr)->physical_address);
    CHECK(data[1] == std::byte{});
    put(addr + 1, 42);
    if (mode == "tickets")
    {
        // The executable reader uses one provider operation across both spans.
        std::array<std::byte, 2> image{};
        const std::span<std::byte> spans[]{{image.data(), 1}, {image.data() + 1, 1}};
        CHECK(linked->read_image(size, spans) && image[1] == std::byte{42});
        auto* file = native::disk::find(*node);
        const auto park = [&](u8 value)
        {
            fs::SyncTicket ticket{};
            usize at = size + 2;
            std::byte input{value};
            {
                const fs::SyncScope scope(node, ticket);
                device.starting = true;
                const auto result = node->write_some(at, {&input, 1}, false);
                device.starting = false;
                CHECK(!result && result.status().code() == StatusCode::would_block);
            }
            CHECK(ticket.waiting && ticket.accepted == 1 && !ticket.retry);
            CHECK(data[2] == input && !fs::mapped::gate.held());
            return ticket;
        };
        auto writer = park(43);
        fs::SyncTicket sync{}, shrink{}, periodic{};
        {
            const fs::SyncScope scope(node, sync);
            CHECK(linked->sync_persistent().code() == StatusCode::would_block && sync.retry);
        }
        {
            const fs::SyncScope scope(node, shrink);
            CHECK(node->truncate(size).code() == StatusCode::would_block && shrink.retry);
        }
        {
            const fs::SyncScope scope(nullptr, periodic);
            CHECK(volume.commit_due(1).code() == StatusCode::would_block && periodic.retry);
        }
        CHECK(device.pending && file->dirty && file->error && hw::user_range(r.native_space, addr, 1, true));
        data[1] = std::byte{44};
        {
            const smp::ScopedHostedCpu peer(1);
            while (sync.mount)
            {
                const auto status = sync.poll();
                CHECK(status || status.code() == StatusCode::would_block);
                CHECK(!fs::mapped::gate.held() && !smp::lock_violation_count(1));
            }
        }
        CHECK(shrink.poll() && periodic.poll() && writer.poll());
        CHECK(!device.pending && file->dirty);

        // A transfer error must survive the barrier even with a ticket available.
        mock::fail_remap = true;
        const auto before = device.flushes;
        {
            fs::SyncTicket failed{};
            const fs::SyncScope scope(node, failed);
            CHECK(node->sync().code() == StatusCode::busy && !failed.mount);
        }
        mock::fail_remap = false;
        CHECK(device.flushes > before && file->dirty);
        fs::SyncTicket barrier{};
        {
            const fs::SyncScope scope(node, barrier);
            CHECK(node->sync_persistent().code() == StatusCode::would_block);
        }
        CHECK(barrier.waiting && !barrier.retry && !file->dirty);
        put(addr + 3, 45);
        CHECK(barrier.poll(true) && file->dirty);
        writer = park(46);
        CHECK(native::native_msync(r, addr, size, 4) && !device.pending && writer.poll());
        CHECK(!file->dirty && data[1] == std::byte{44} && data[3] == std::byte{45});

        // A new fsync wins admission before each pass that retires a joined ticket.
        auto* log = root->create_child_retained("log", {}).value();
        const auto block_size = node->metadata().block_size;
        fs::set_storage_housekeeping(
            [](void* mount, u64 now) { return static_cast<fs::Ext4FileSystem*>(mount)->commit_due(now); },
            &volume
        );
        u64 now = 1;
        CHECK(fs::run_storage_housekeeping(now));
        for (u8 value : {61, 62})
        {
            put(addr, value);
            device.watched = {data, block_size};
            const auto tick = now + fs::storage_housekeeping_interval_ns;
            CHECK(fs::run_storage_housekeeping(tick - 1) && file->dirty);
            for (u32 joined = 0; joined <= fs::SyncTicket::join_limit; ++joined)
            {
                fs::SyncTicket other{};
                {
                    const fs::SyncScope scope(log, other);
                    CHECK(log->sync().code() == StatusCode::would_block && !other.retry);
                }
                now = tick + joined * 100'000;
                CHECK(fs::run_storage_housekeeping(now));
                if (joined < fs::SyncTicket::join_limit)
                {
                    CHECK(device.pending && file->dirty);
                }
                CHECK(other.poll(true));
            }
            CHECK(!file->dirty && !volume.durable_report().dirty_pages && !device.pending);
            CHECK(device.watched.empty() && device.flushes > device.flushes_at_write);
            CHECK(!hw::user_range(r.native_space, addr, 1, true));
        }
        CHECK(fs::stop_storage_housekeeping() && log->release());

        const bool split = block_size == 1024;
        if (split)
        {
            const std::string payload(10 * 1024 * 1024, 't');
            CHECK(node->write(4 * size, {reinterpret_cast<const std::byte*>(payload.data()), payload.size()}));
            CHECK(node->sync());
        }
        const auto commits = volume.durable_report().commits;
        const auto tail = base + 2 * size;
        put(tail + 2, 91);
        fs::SyncTicket owner{};
        {
            const fs::SyncScope scope(node, owner);
            device.starting = true;
            CHECK(node->truncate(size + 4).code() == StatusCode::would_block);
            device.starting = false;
        }
        CHECK(owner.waiting && !owner.retry && !fs::mapped::gate.held());
        CHECK(!record(tail) && !file->dirty && file->size == size + 4);
        CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::bus_error);
        if (split)
        {
            while (volume.durable_report().commits == commits)
            {
                CHECK(owner.poll().code() == StatusCode::would_block);
            }
            CHECK(!owner.waiting && !device.pending && !fs::mapped::gate.held());
            CHECK(owner.poll().code() == StatusCode::would_block);
            CHECK(device.pending && !record(tail) && !file->dirty && file->size == size + 4);
        }
        CHECK(owner.poll(true) && !device.pending);
        CHECK(volume.durable_report().commits >= commits + (split ? 2 : 1));
        CHECK(node->truncate(size * 2 + 7));
        CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::resolved);
        CHECK(reinterpret_cast<std::byte*>(record(tail)->physical_address)[2] == std::byte{});
        writer = park(47);
        CHECK(node->truncate(size + 4) && !device.pending && writer.poll());
        put(addr + 1, 48);
        writer = park(49);
        CHECK(vfs.detach(mount.value()).code() == StatusCode::busy && !device.pending && writer.poll());
        CHECK(!file->dirty);
        put(addr + 3, 50);
        {
            const sched::AddressSpaceGate::Hold hold(r.mm);
            CHECK(native::native_munmap(r, base, 4 * size));
            CHECK(native::native_munmap(r, second, size));
        }
        CHECK(file->dirty && !file->aliases);
        writer = park(51);
        bool lost{};
        CHECK(native::shutdown_mapped_files(lost) && !lost && !device.pending && writer.poll());
        native::release_address_space(r);
        CHECK(node->release() && linked->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        static fs::Ext4FileSystem reopened;
        CHECK(reopened.mount(device, false));
        auto* saved = reopened.root()->lookup_child_retained("db").value();
        const auto bytes = saved->read(size, 5);
        CHECK(bytes && bytes.value().data[0] == std::byte{62});
        CHECK(bytes && bytes.value().size == 4 && bytes.value().data[1] == std::byte{48});
        CHECK(bytes.value().data[2] == std::byte{51} && bytes.value().data[3] == std::byte{50});
        CHECK(saved->release() && !mock::used_frames() && !smp::lock_violation_count(smp::current_cpu()));
        CHECK(!native::page_pool.object_count());
        CHECK(!std::fclose(device.image));
        std::puts("PASS mapped stores across parked writes, barriers, shrink, detach and shutdown");
        return 0;
    }
    // Evict the backing cache page before reading through the other name.
    auto* pressure = root->create_child_retained("pressure", {}).value();
    CHECK(pressure->truncate(9 * size));
    for (usize i = 0; i < 9; ++i)
    {
        CHECK(pressure->read(i * size, 1));
    }
    CHECK(!node->page_cache()->lookup(1));
    if (argc == 3 && std::string_view(argv[2]) == "recovery-flag")
    {
        // Model a later file's barrier after shutdown has reported a loss.
        CHECK(fs::mapped::provider->data_lost(*pressure));
        CHECK(node->sync());
        // A later commit must remember the flag is already durable.
        device.fail_recovery = true;
        const std::byte marker{13};
        CHECK(pressure->write(0, {&marker, 1}) && pressure->sync() && device.recovery);
        native::release_address_space(r);
        CHECK(pressure->release() && linked->release() && node->release() && vfs.detach(mount.value()));
        CHECK(!std::fclose(device.image));
        return 0;
    }
    CHECK(pressure->release() && root->remove("pressure", false));
    CHECK(linked->read(size + 1, 1).value().data[0] == std::byte{42});
    bool lost{};
    if (mode == "near-full" || mode == "last-loss" || mode == "flag-failure")
    {
        const auto block = node->filesystem_statistics().value().block_size;
        device.descriptor_sector = block == 4096 ? 8 : 4;
        if (block == size)
        {
            // The mapped hole will need a fifth extent and a tree block.
            const std::byte byte{1};
            for (usize i = 0; i < 4; ++i)
            {
                CHECK(node->write((4 + 2 * i) * size, {&byte, 1}));
            }
        }
        auto* other = root->create_child_retained("other", {}).value();
        const auto end = fill(*other, 0);
        CHECK(other->sync());
        const auto left = block == 1024 ? 3u : 1u;
        const auto free = node->filesystem_statistics().value().free_blocks;
        CHECK(free <= left && other->truncate(end - (left - free) * block) && other->sync());
        CHECK(node->filesystem_statistics().value().free_blocks == left);
        CHECK(node->sync().code() == StatusCode::no_space);
        if (mode == "near-full")
        {
            for (usize pass = 1; pass <= 3; ++pass)
            {
                device.descriptor_reads = 0;
                CHECK(volume.commit_due(pass) && native::disk::find(*node)->dirty);
                CHECK(device.descriptor_reads < 16); // Less than half the groups.
            }
        }
        native::release_address_space(r);
        CHECK(node->release() && linked->release() && other->release());
        device.fail_recovery = mode == "flag-failure";
        if (device.fail_recovery)
        {
            CHECK(native::shutdown_mapped_files(lost).code() == StatusCode::io_error);
            CHECK(!lost && console.empty() && mock::used_frames());
            CHECK(volume.freeze_clean().code() == StatusCode::io_error);
            // The fixture must release the frame that shutdown refused to drop.
            const fs::mapped::Hold hold;
            auto* file = native::disk::find(*node);
            CHECK(file && file->dirty);
            native::disk::drop_dirty(*file);
            CHECK(native::disk::reclaim(*file, true));
        }
        else
        {
            CHECK(native::shutdown_mapped_files(lost) && lost && !mock::used_frames());
            CHECK(volume.durable_report().data_lost && device.recovery);
            CHECK(volume.freeze_clean().code() == StatusCode::busy && device.recovery);
        }
        CHECK(!std::fclose(device.image));
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "reclaim")
    {
        auto* temp = root->create_child_retained("temp", {}).value();
        const std::byte byte{9};
        for (usize i = 0; i < 4; ++i)
        {
            CHECK(temp->write(2 * i * size, {&byte, 1}));
        }
        CHECK(temp->truncate(9 * size));
        CHECK(node->write(0, {&byte, 1}));
        auto* other = root->create_child_retained("other", {}).value();
        const auto end = fill(*other, 0);
        CHECK(other->sync() && other->truncate(end - size));
        // The directory needs the block still owned on disk.
        const auto commits = volume.durable_report().commits;
        CHECK(root->create("dir", fs::NodeType::directory));
        CHECK(volume.durable_report().commits == commits + 1);
        CHECK(root->remove("dir", true) && other->sync());
        // The fifth extent needs a tree block too. Undo returns the data block.
        CHECK(temp->write(8 * size, {&byte, 1}).code() == StatusCode::no_space);
        CHECK(root->create("dir", fs::NodeType::directory));
        // A block allocated and freed in this batch is reusable before commit.
        CHECK(root->create("next", fs::NodeType::directory).code() == StatusCode::no_space);
        CHECK(root->remove("dir", true) && root->create("next", fs::NodeType::directory));
        CHECK(other->sync());
        // The hole at the head must not starve the overwrite behind it.
        put(base, 73);
        put(base + 2 * size + 2, 5);
        CHECK(volume.commit_due(1));
        CHECK(!native::disk::lookup(*native::disk::find(*node), 0)->dirty);
        put(shared(temp, 8 * size, size, 3, true).value(), 9);
        CHECK(root->remove("temp", false));
        native::release_address_space(r);
        CHECK(native::disk::find(*node)->dirty && native::disk::find(*temp)->dirty);
        CHECK(temp->release() && other->release());
        CHECK(native::shutdown_mapped_files(lost) && !lost && console.empty());
        CHECK(!mock::used_frames() && !volume.durable_report().data_lost);
        CHECK(node->read(0, 1).value().data[0] == std::byte{73});
        CHECK(node->read(size + 1, 1).value().data[0] == std::byte{42});
        CHECK(node->read(2 * size + 2, 1).value().data[0] == std::byte{5});
        CHECK(node->release() && linked->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!std::fclose(device.image));
        std::puts("PASS mapped allocation rollback and shutdown orphan release before retry");
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "shutdown")
    {
        auto* other = root->create_child_retained("other", {}).value();
        fill(*other, 0);
        put(shared(other, 0, size, 3, true).value(), 71);
        put(base + 2 * size + 2, 5); // The partial last page: seven bytes.
        CHECK(node->sync().code() == StatusCode::no_space);
        CHECK(node->release() && linked->release() && other->release());
        ShutdownModel model{volume, vfs, mount.value(), r};
        ShutdownCoordinator coordinator{model};
        const ShutdownOwner owner{&model, 1, 1, 1};
        CHECK(coordinator.bind_original_init(owner));
        const ShutdownCaller caller{owner, 1, 1, true, {}};
        const auto ticket = coordinator.prepare(caller, SystemPowerAction::poweroff);
        CHECK(ticket && coordinator.commit(caller, ticket.value()));
        console.clear();
        CHECK(coordinator.advance());
        CHECK(coordinator.consume_action().value() == SystemPowerAction::poweroff);
        std::fputs(console.c_str(), stdout);
        CHECK(console.starts_with("OK_STORAGE_LOST file=\"") && console.find(" bytes=4103 ") != std::string::npos);
        CHECK(console.find('\n') == console.size() - 1);
        CHECK(model.data_lost && native::runtime_failure);
        CHECK(volume.durable_report().frozen && volume.durable_report().data_lost);
        CHECK(!root->create("late", fs::NodeType::regular));
        for (auto& file : native::disk::files)
        {
            CHECK(!file.node);
        }
        CHECK(!smp::lock_violation_count(smp::current_cpu()));
        CHECK(!std::fclose(device.image));
        std::puts("PASS shutdown on a full volume goes on without a clean seal");
        return 0;
    }
    if (argc == 3 && std::string_view(argv[2]) == "enospc")
    {
        auto* other = root->create_child_retained("other", {}).value();
        auto end = fill(*other, 0);
        const auto good = shared(other, 0, size, 3, true).value();
        CHECK(good == second + size);
        put(good, 71);
        auto before = device.flushes;
        CHECK(other->sync_persistent() && device.flushes > before);
        CHECK(hw::user_range(r.native_space, addr, 1, true));
        CHECK(!native::disk::find(*other)->dirty);
        const auto full = [&](Status status)
        {
            CHECK(status.code() == StatusCode::no_space && device.flushes > before);
            before = device.flushes;
        };
        before = device.flushes;
        full(node->sync());
        put(good, 72);
        full(native::native_msync(r, second, 2 * size, 4));
        CHECK(!native::disk::find(*other)->dirty);
        put(good, 73);
        full(volume.sync());
        CHECK(!native::disk::find(*other)->dirty);
        full(vfs.detach(mount.value()));
        full(volume.freeze_clean());
        CHECK(!volume.durable_report().frozen);
        put(good, 74);
        device.descriptor_reads = 0;
        CHECK(volume.commit_due(1) && volume.commit_due(2));
        CHECK(!device.descriptor_reads && !native::disk::find(*other)->dirty);
        CHECK(other->read(0, 1).value().data[0] == std::byte{74});
        CHECK(other->sync() && root->sync());

        // The first unmap must preserve the other alias even on a full disk.
        const auto frames = mock::used_frames();
        auto* orphan = root->create_child_retained("orphan", {}).value();
        CHECK(orphan->truncate(size));
        const auto first = shared(orphan, 0, size, 3, true).value();
        const auto alias = shared(orphan, 0, size, 1, false).value();
        CHECK(root->remove("orphan", false) && orphan->release());
        put(first, 97);
        CHECK(native::native_munmap(r, first, size));
        CHECK(native::disk::find(*orphan)->dirty);
        CHECK(*reinterpret_cast<std::byte*>(record(alias)->physical_address) == std::byte{97});
        CHECK(native::native_munmap(r, alias, size));
        CHECK(!native::disk::find(*orphan) && mock::used_frames() == frames);
        CHECK(native::runtime_failure);

        // An unlinked file that is still open keeps its bytes and its error.
        auto* open = root->create_child_retained("open", {}).value();
        CHECK(open->truncate(size));
        const auto window = shared(open, 0, size, 3, true).value();
        put(window, 98);
        CHECK(native::native_munmap(r, window, size));
        CHECK(open->release());
        // If a sole-reference check runs while linked, open and unlink just after it.
        static const auto* provider = fs::mapped::provider;
        static fs::Node* reopened{};
        static const auto reopen = [root]
        {
            const smp::ScopedHostedCpu cpu(1);
            reopened = root->lookup_child_retained("open").value();
            CHECK(root->remove("open", false));
        };
        const fs::mapped::Provider race{
            [](const fs::Node& file)
            {
                const bool sole = provider->sole_reference(file);
                if (sole && !reopened)
                {
                    reopen();
                }
                return sole;
            },
            provider->data_lost,
            provider->check_write
        };
        fs::mapped::provider = &race;
        CHECK(volume.commit_due(3));
        fs::mapped::provider = provider;
        if (!reopened)
        {
            reopen();
        }
        CHECK(reopened == open && volume.commit_due(4));
        CHECK(open->read(0, 1).value().data[0] == std::byte{98});
        full(open->sync());
        CHECK(open->read(0, 1).value().data[0] == std::byte{98});
        CHECK(open->release() && volume.commit_due(5));
        CHECK(!native::disk::find(*open) && mock::used_frames() == frames);

        // Saved errors of closed files give their table entries back.
        std::array<char, 4> name{'s'};
        for (usize i = 0; i < native::disk::files.size() - 1; ++i)
        {
            name[1] = char('0' + i / 10);
            name[2] = char('0' + i % 10);
            auto* file = root->create_child_retained(name.data(), {}).value();
            CHECK(file->truncate(size));
            const auto range = shared(file, 0, size, 3, true);
            if (i + 2 < native::disk::files.size())
            {
                put(range.value(), 99);
                CHECK(native::native_munmap(r, range.value(), size));
            }
            else
            {
                CHECK(range.status().code() == StatusCode::no_memory);
                end -= 80 * size;
                CHECK(other->truncate(end) && volume.sync());
                const auto late = shared(file, 0, size, 3, true);
                CHECK(late && native::native_munmap(r, late.value(), size));
            }
            CHECK(file->release());
        }
        CHECK(mock::used_frames() == frames);
        CHECK(!native::disk::find(*node)->dirty);
        end = fill(*other, end);
        CHECK(other->sync());
        before = device.flushes;
        full(linked->sync());
        CHECK(node->sync());
        CHECK(node->read(size + 1, 1).value().data[0] == std::byte{42});

        // Keep a second hole dirty through retirement and the final shutdown retry.
        put(base, 81);
        CHECK(native::native_munmap(r, good, size));
        native::release_address_space(r);
        CHECK(native::mapped_files_pending());
        native::drain_mapped_files();
        CHECK(native::disk::find(*node)->dirty && mock::used_frames() == 1);
        before = device.flushes;
        full(volume.freeze_clean());
        CHECK(!volume.durable_report().frozen);
        CHECK(root->remove("link", false) && linked->release());
        CHECK(native::disk::find(*node));
        CHECK(root->remove("db", false));
        CHECK(node->release());
        CHECK(native::shutdown_mapped_files(lost) && !lost);
        CHECK(!mock::used_frames() && !native::disk::find(*node) && native::runtime_failure);
        CHECK(console.empty() && !volume.durable_report().data_lost);
        CHECK(other->release() && vfs.detach(mount.value()) && volume.freeze_clean());
        CHECK(!smp::lock_violation_count(smp::current_cpu()));
        CHECK(!std::fclose(device.image));
        std::puts("PASS mapped ENOSPC isolation, barriers, retry and shutdown");
        return 0;
    }
    if (argc == 3)
    {
        auto* orphan = root->create_child_retained("orphan", {}).value();
        CHECK(orphan->truncate(size));
        const auto unlinked = shared(orphan, 0, size, 3, true).value();
        CHECK(root->remove("orphan", false) && orphan->release());
        device.fail = true;
        CHECK(native::native_msync(r, addr, size, 4).code() == StatusCode::io_error);
        CHECK(node->sync().code() == StatusCode::io_error);
        // Final release now fails while draining the orphan on the quarantined mount.
        CHECK(native::native_munmap(r, unlinked, size));
        CHECK(!native::disk::find(*orphan) && native::runtime_failure);
        native::release_address_space(r);
        // A dead device is not a full volume. The bytes reached the ext4 cache,
        // so no mapped page is given up, but the seal refuses.
        CHECK(native::shutdown_mapped_files(lost) && !lost);
        CHECK(!mock::used_frames());
        CHECK(node->release() && linked->release());
        CHECK(volume.freeze_clean().code() == StatusCode::io_error && !volume.durable_report().frozen);
        CHECK(!std::fclose(device.image));
        std::puts("PASS mapped write-back device failure reaches msync, fsync and the seal");
        return 0;
    }
    sched::ProcessResources child;
    CHECK(child.native_pages.reserve(native::page_pool, 1, true));
    {
        const native::ShmGate::Guard mappings(native::shm_gate);
        const sched::AddressSpaceGate::Hold hold(r.mm);
        CHECK(native::disk::inherit(child, *record(addr), *native::owned_frame(r.native_pages, *record(addr))));
        child.native_space = native::create_page_space(child.native_pages).value();
    }
    CHECK(mock::page(child.native_space, addr)->physical_address == record(addr)->physical_address);
    CHECK(!hw::user_range(child.native_space, addr, 1, true));
    {
        const sched::AddressSpaceGate::Hold hold(child.mm);
        CHECK(native::resolve_withheld(child, child.native_space, addr, 1).value() == 1);
    }
    CHECK(hw::user_range(child.native_space, addr, 1, true));
    data[0] = std::byte{38};
    const std::byte marker{77};
    CHECK(linked->write(size + 2, {&marker, 1}));
    CHECK(data[1] == std::byte{42} && data[2] == marker);
    CHECK(native::native_msync(r, addr, 1, 5).code() == StatusCode::invalid_argument);
    CHECK(!native::native_msync(r, addr + 1, 1, 4));
    CHECK(native::native_msync(r, base, size * 4, 4));
    CHECK(!hw::user_range(r.native_space, addr, 1, true));
    CHECK(!volume.durable_report().dirty_pages);
    CHECK(!hw::user_range(child.native_space, addr, 1, true));
    {
        const sched::AddressSpaceGate::Hold hold(child.mm);
        CHECK(native::resolve_withheld(child, child.native_space, addr, 1).value() == 1);
    }
    data[0] = std::byte{39};

    struct Picture final : ModuleFileOperations
    {
        usize closes{}, releases{};

        void map_close(ModuleFile&, void*) override
        {
            ++closes;
        }

        void release(ModuleFile&) override
        {
            ++releases;
        }
    } picture;

    auto view = fs::kernel_module_files.create_anonymous(0, picture, nullptr, 2, "picture");
    CHECK(
        view
        && native::native_mmap_module(child, addr + size, size, true, view.value(), &picture, 0, hw::page_read, true)
    );
    const auto aliases = native::disk::find(*node)->aliases;
    auto previous = native::ImageRetirementReservation::reserve();
    auto replacement = modeled_image();
    mock::device_clear_root = ~uptr{0};
    CHECK(
        native::retire_then_install(
            child,
            replacement,
            previous.value(),
            [&]
            {
                CHECK(!mock::device_clear_root && picture.closes == 1 && picture.releases == 1);
                CHECK(!native::module_mappings.areas_of(&child) && native::disk::find(*node)->aliases == aliases - 1);
                return Status{};
            }
        )
    );
    CHECK(!native::disk::find(*node)->dirty && replacement.retire());
    // Store again from a second modeled CPU while the first sync is writing.
    put(addr + 3, 52);
    device.owner = &r;
    device.node = node;
    device.address = addr;
    CHECK(node->sync() && !device.owner);
    CHECK(native::disk::find(*node)->dirty && data[3] == std::byte{53});
    CHECK(node->sync());
    put(addr + 4, 54);
    CHECK(volume.commit_due(1));
    CHECK(volume.commit_due(7'000'000'000ULL));
    CHECK(!hw::user_range(r.native_space, addr, 1, true));
    CHECK(!volume.durable_report().dirty_pages);
    CHECK(native::native_mprotect(r, addr, size, 0));
    CHECK(native::native_mprotect(r, addr, size, 3));
    put(addr + 5, 55);
    mock::fail_remap = true;
    CHECK(!native::native_msync(r, addr, size, 4));
    mock::fail_remap = false;
    CHECK(native::native_msync(r, addr, size, 4));
    put(addr + 5, 55);
    mock::fail_remap = true;
    CHECK(volume.commit_due(8'000'000'000ULL));
    mock::fail_remap = false;
    CHECK(node->sync().code() == StatusCode::busy);
    CHECK(node->sync());
    CHECK(vfs.detach(mount.value()).code() == StatusCode::busy);
    CHECK(volume.freeze_clean().code() == StatusCode::busy);
    CHECK(native::native_mremap(r, base, size * 4, size * 5, true).status().code() == StatusCode::unsupported);
    CHECK(native::native_mremap(r, base, size * 4, size * 3, false));
    CHECK(native::native_msync(r, base, size * 4, 4).code() == StatusCode::no_memory);
    const auto tail = base + 2 * size;
    put(tail + 2, 91);
    CHECK(node->truncate(2 * size));
    const auto blocks = node->query_metadata().value().blocks;
    CHECK(node->truncate(2 * size + 6));
    CHECK(node->sync());
    CHECK(node->query_metadata().value().blocks == blocks);
    CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::resolved);
    CHECK(reinterpret_cast<std::byte*>(record(tail)->physical_address)[2] == std::byte{});
    CHECK(node->append({&marker, 1}).value() == 2 * size + 6);
    CHECK(reinterpret_cast<std::byte*>(record(tail)->physical_address)[6] == marker);
    put(tail + 7, 90);
    CHECK(node->sync());
    CHECK(node->query_metadata().value().size == size * 2 + 7);
    CHECK(node->truncate(size * 3));
    CHECK(reinterpret_cast<std::byte*>(record(tail)->physical_address)[7] == std::byte{});
    mock::fail_update = true;
    CHECK(!node->truncate(size + 6));
    mock::fail_update = false;
    CHECK(node->query_metadata().value().size == size * 3);
    const auto frame = *native::owned_frame(r.native_pages, *record(tail));
    // A store takes its write fault, then a shrink that fails revokes the page
    // between the two fault handlers. The access has to be repeated.
    hw::Trap store{};
    store.kind = hw::TrapKind::page_fault;
    store.fault_address = tail + 1;
    CHECK(!hw::user_range(r.native_space, tail, 1, true));
    const auto entered = r.mm.translation_sequence.load();
    CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::none);
    CHECK(native::page_pool.pin(frame));
    CHECK(node->truncate(size + 6).code() == StatusCode::busy);
    CHECK(native::page_pool.unpin(frame));
    CHECK(native::resolve_user_fault(r, store, entered));
    CHECK(!native::resolve_user_fault(r, store, r.mm.translation_sequence.load()));
    CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::resolved);
    CHECK(node->truncate(size + 6));
    CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::bus_error);
    CHECK(node->write(size * 2 + 1, {&marker, 1}));
    CHECK(native::resolve_shm_fault(r, tail) == native::ModuleFaultResult::resolved);
    auto* restored = reinterpret_cast<std::byte*>(record(tail)->physical_address);
    CHECK(restored[0] == std::byte{} && restored[1] == marker);
    put(addr + 6, 56);
    CHECK(native::native_munmap(r, addr, size));
    CHECK(!native::disk::find(*node)->dirty);
    CHECK(native::native_munmap(r, second, size));
    auto result = node->read(size, 7).value();
    CHECK(result.data[0] == std::byte{39});
    CHECK(result.data[1] == std::byte{42} && result.data[2] == marker);
    CHECK(result.data[3] == std::byte{53} && result.data[4] == std::byte{54});
    CHECK(result.data[5] == std::byte{55} && result.data[6] == std::byte{56});
    put(base, 92);
    CHECK(native::native_mmap(r, base, size, 3, 0x32, ~uptr{0}, 0));
    CHECK(node->read(0, 1).value().data[0] == std::byte{92});
    CHECK(linked->release());
    CHECK(root->remove("link", false) && root->remove("db", false));
    CHECK(node->release());
    put(tail, 96);
    auto* kept = root->create_child_retained("db", {}).value();
    CHECK(kept != node && kept->truncate(size * 2));
    auto fresh = shared(kept, size, size, 3, true).value();
    CHECK(record(fresh)->physical_address != record(tail)->physical_address);
    put(fresh + 20, 103);
    CHECK(kept->release());
    native::release_address_space(r);
    CHECK(native::mapped_files_pending() && native::disk::find(*kept)->dirty);
    native::drain_mapped_files();
    for (auto& file : native::disk::files)
    {
        CHECK(!file.node);
    }
    CHECK(!mock::used_frames() && !mock::live_spaces());
    CHECK(vfs.detach(mount.value()));
    CHECK(volume.freeze_clean() && !volume.durable_report().data_lost);
    CHECK(!root->page_cache());
    static fs::Ext4FileSystem reopened;
    CHECK(reopened.mount(device, false));
    auto* persisted = reopened.root()->lookup_child_retained("db").value();
    CHECK(!persisted->page_cache());
    auto payload = persisted->read(size, 21);
    CHECK(payload && payload.value().size == 21 && payload.value().data[20] == std::byte{103});
    CHECK(persisted->release());
    CHECK(!smp::lock_violation_count(smp::current_cpu()));
    CHECK(!std::fclose(device.image));
    return 0;
}
