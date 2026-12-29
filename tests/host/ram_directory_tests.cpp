// Simulated CPUs. Private access lets the model stop a lookup after its acquire load.
#include "../../src/fs/path_metrics.hpp"
#include "../../src/fs/ram_directory.hpp"
#include "../../src/fs/ram_lookup_stats.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/user/native_shared_files.hpp"

#include <cassert>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

using namespace ok;
using namespace ok::fs;
using namespace ok::smp;

namespace
{
u64 locks()
{
    return lock_stat_total(LockStat::ram_topology, false);
}

RamNode* lookup(RamNode& directory, std::string_view name)
{
    auto found = directory.lookup_child_retained(name);
    assert(found);
    auto* node = static_cast<RamNode*>(found.value());
    assert(node->release());
    return node;
}

#if defined(OK_RAM_DIRECTORY_INDEX)
RamNode* warm(RamNode& directory, std::string_view name)
{
    for (int i = 0; i < RamDirectoryIndex::max_threshold && !directory.index_.load(); ++i)
    {
        lookup(directory, name);
    }
    assert(directory.index_.load());
    const auto before = locks();
    auto* node = lookup(directory, name);
    assert(locks() == before);
    return node;
}

#endif

void missing(RamNode& parent, std::string_view name)
{
    const auto before = locks();
    assert(parent.lookup_child_retained(name).status().code() == StatusCode::not_found);
    assert(locks() == before + 1);
}

void namespace_cost()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto scheduler = std::make_unique<sched::Scheduler>();
    driver::ConsoleDriver console;
    auto service = std::make_unique<posix::PosixService>();
    assert(console.start() && service->initialize(*fs, console, *scheduler));
    static unsigned clocks;
    fs->set_ram_clock(
        [](EpochTimestamp& t)
        {
            t.seconds = ++clocks;
            return true;
        }
    );
    const auto once = [](unsigned probes)
    {
        const auto& m = path_metrics;
        assert(m.ram_probes == probes && !m.leaf_copies);
        assert(!m.notify_names && !m.notify_keys && !m.notify_slots && !m.notify_locks);
    };
    for (auto flags : {posix::o_CREAT, posix::o_CREAT | posix::o_EXCL, posix::o_CREAT | posix::o_NOFOLLOW})
    {
        clocks = 0;
        path_metrics = {};
        auto file = service->open("/once", flags | posix::o_RDWR, 0600);
        assert(file && service->close(file.value()));
        once(1);
        assert(clocks == 2 && !path_metrics.entry_copies && path_metrics.walks == 1);
        assert(
            path_metrics.description_slots == 1 && !path_metrics.description_retains && path_metrics.credentials == 1
        );
        path_metrics = {};
        assert(service->truncate("/once", 12));
        once(1);
        path_metrics = {};
        assert(service->unlink("/once"));
        once(1);
        assert(path_metrics.ram_metadata == 1 && clocks == 5);
    }
    path_metrics = {};
    assert(service->mkdir("/empty"));
    once(1);
    assert(!path_metrics.entry_copies && path_metrics.credentials == 1);
    path_metrics = {};
    assert(service->rmdir("/empty"));
    once(1);
    path_metrics = {};
    assert(service->symlinkat("destination", posix::at_FDCWD, "/sym"));
    once(1);
    assert(!path_metrics.entry_copies && path_metrics.credentials == 1);
    path_metrics = {};
    std::array<std::byte, 4> prefix;
    assert(service->readlinkat(posix::at_FDCWD, "/sym", prefix).value() == prefix.size());
    assert(prefix.back() == std::byte{'t'} && !path_metrics.path_copies);
    once(1);
#if !defined(OK_RAM_DIRECTORY_INDEX)
    assert(!path_metrics.ram_metadata);
#endif
    path_metrics = {};
    assert(service->link("/sym", "/second"));
    once(2);
    assert(path_metrics.entry_copies == 1);
    path_metrics = {};
    assert(service->rename("/second", "/third"));
    once(2);
    assert(path_metrics.walks == 1);
    assert(service->unlink("/sym") && service->unlink("/third"));
    // The missing target outlives the walk's expansion buffer.
    assert(service->symlinkat("target", posix::at_FDCWD, "/dangling"));
    path_metrics = {};
    const auto through = service->open("/dangling", posix::o_CREAT);
    assert(through && service->close(through.value()) && path_metrics.leaf_copies == 1);
    assert(service->unlink("/target") && service->unlink("/dangling"));
}

void large_directory()
{
    using namespace user::native;

    struct Pages
    {
        alignas(4096) std::array<std::byte, 512 * 4096> bytes;
        memory::FrameMetadataStorage<512> metadata;
        memory::FrameAllocator frames;
        NativePagePool pool;
        SharedMemoryFiles files;
    };

    auto pages = std::make_unique<Pages>();
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(pages->bytes.data()),
        pages->bytes.size(),
        memory::RegionType::usable
    };
    assert(pages->frames.initialize({&region, 1}, 4096, pages->metadata.bytes));
    assert(pages->pool.activate(pages->frames, NativePagePool::Source::linker_reserved, 400));
    assert(pages->files.bind(pages->pool));
    auto fs = std::make_unique<VirtualFileSystem>();
    assert(fs->mount_shm(pages->files.storage()) && fs->create("/many", NodeType::directory));
    for (unsigned i = 0; i < 1000; ++i)
    {
        assert(fs->create("/many/" + std::to_string(i), NodeType::directory));
    }
    auto held = fs->resolve({}, "/many");
    assert(held);
    auto* directory = held.value().node();
    path_metrics = {};
    for (usize start = 0; start < 1000;)
    {
        auto page = directory->list_from(start, DirectoryReadIntent::dirents);
        assert(page && page.value().count);
        for (usize i = 0; i < page.value().count; ++i)
        {
            const auto& item = page.value().entries[i];
            assert(item.name.view() == std::to_string(start++));
            assert(item.metadata.type == NodeType::directory && item.metadata.attributes.inode);
        }
    }
    assert(!path_metrics.directory_skips && path_metrics.directory_entries == 1000 && !path_metrics.ram_metadata);
    assert(directory->list_from(990).value().entries[0].name.view() == "990" && path_metrics.directory_skips <= 10);
    path_metrics = {};
    assert(fs->rmdir("/many/998"));
    assert(path_metrics.ram_candidates < 16 && path_metrics.ram_probes <= 2);
    assert(directory->list_from(998).value().entries[0].name.view() == "999");
    assert(fs->rename("/many/999", "/many/changed"));
    assert(!directory->lookup_child_retained("999"));
    auto changed = directory->lookup_child_retained("changed");
    assert(changed && changed.value()->release());
}

void walk_cost()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto scheduler = std::make_unique<sched::Scheduler>();
    driver::ConsoleDriver console;
    auto service = std::make_unique<posix::PosixService>();
    assert(console.start() && service->initialize(*fs, console, *scheduler));
    for (auto directory : {"/a", "/a/b", "/a/b/c", "/a/b/c/d", "/a/b/c/d/e"})
    {
        assert(fs->create(directory, NodeType::directory));
    }
    for (auto path : {"/f", "/a/b/f", "/a/b/c/d/e/f"})
    {
        assert(fs->create(path, NodeType::regular));
        const auto depth = std::string_view(path).size() / 2;
#if defined(OK_RAM_DIRECTORY_INDEX)
        const auto metadata = depth + 1, combined = usize{0};
#else
        const auto metadata = usize{1}, combined = depth;
#endif
        // Include the first lookup and hits after the index has warmed.
        for (usize i = 0; i < 16; ++i)
        {
            path_metrics = {};
            auto stat = service->stat(path);
            assert(stat && path_metrics.ram_metadata == metadata && path_metrics.ram_searches == combined);
            assert(path_metrics.ram_retains == depth && path_metrics.ram_releases == depth);
            assert(path_metrics.admissions == 1 && path_metrics.credentials == 1);
            assert(!path_metrics.path_copies && path_metrics.separators == depth);
            assert(!path_metrics.mount_slots && !path_metrics.wait_slots);
            path_metrics = {};
            sched::lookup_counts = {};
            const auto tables = lock_stat_total(LockStat::ofd_table, false);
            auto opened = service->open(path, posix::o_RDONLY);
            assert(opened && path_metrics.ram_metadata == metadata && path_metrics.ram_searches == combined);
            assert(path_metrics.ram_retains == depth && path_metrics.ram_releases == depth - 1);
            assert(sched::lookup_counts.slots == 2);
            assert(lock_stat_total(LockStat::ofd_table, false) - tables == 2);
            assert(!path_metrics.description_retains && path_metrics.description_slots == 1);
            assert(path_metrics.admissions == 1 && path_metrics.credentials == 1 && path_metrics.walks == 1);
            assert(!path_metrics.mount_slots && !path_metrics.wait_slots);
            sched::lookup_counts = {};
            assert(service->close(opened.value()));
            assert(path_metrics.ram_releases == depth);
            assert(sched::lookup_counts.slots == 1 && sched::lookup_counts.descriptions == 0);
            assert(lock_stat_total(LockStat::ofd_table, false) - tables == 3);
            assert(!path_metrics.desktop_purges && !path_metrics.retired_copies);
            assert(path_metrics.notify_checks == 3); // Track the name, publish open, close.
        }
        std::printf("RAM stat/open depth=%zu metadata=%zu open-close slots=3 ofd=3\n", depth, metadata);
    }
    {
        VirtualFileSystem::OperationGuard operation(*fs);
        assert(operation);
        assert(fs->queue_operation_wait({1, 1, 1}).value());
        assert(fs->queue_operation_wait({1, 2, 1}).value());
        assert(fs->cancel_operation_wait({1, 1, 1}));
        path_metrics = {};
    }
    assert(path_metrics.wait_slots == 1 && fs->take_ready_operation_wait().value().thread == 2);
    assert(service->stat("/") && service->stat("/.") && service->stat("/a/.."));
    assert(service->stat("/f/b").status().code() == StatusCode::not_directory);
    auto mount = fs->mount_ram_owned("/a");
    assert(mount && !service->stat("/a/b/f") && path_metrics.crossings == 1);
    assert(fs->detach(mount.value()));
    auto root = fs->mount_ram_owned("/");
    assert(root && !service->stat("/f") && fs->detach(root.value()));
    path_metrics = {};
    assert(service->stat("/a/b/f") && !path_metrics.mount_slots && !path_metrics.wait_slots);
    assert(fs->create({}, "/alias", NodeType::symlink, 0777, 0, 0, "a/b"));
    assert(
        service->stat("/alias/f")
        && service->statat(posix::at_FDCWD, "/alias", posix::at_SYMLINK_NOFOLLOW).value().type == NodeType::symlink
    );
    assert(fs->create({}, "/second", NodeType::symlink, 0777, 0, 0, "/alias"));
    path_metrics = {};
    assert(service->stat("/second///./f") && path_metrics.path_copies == 2);
    assert(service->stat("/second///f///").status().code() == StatusCode::not_directory);
    assert(service->set_identity(1000, 1000));
    assert(fs->chmod("/a", 0700));
    assert(service->stat("/alias/f").status().code() == StatusCode::denied);
}

void counters()
{
    RamLookupCounter<u32> narrow;
    narrow.low.store(~u32{0});
    assert(narrow.read() == 0xffff'ffff);
    narrow.increment();
    assert(narrow.read() == 0x1'0000'0000);
    narrow.increment();
    assert(narrow.read() == 0x1'0000'0001);

    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    arm_bkl_checks();
    const auto before = locks();
    for (int i = 0; i < 100; ++i)
    {
        lookup(root, "tmp");
    }
    const auto positive = locks() - before;
    {
        ScopedHostedCpu other(2);
        missing(root, "unknown");
    }
    const auto acquired = locks() - before;
    lookup(root, ".");
    const auto totals = ram_lookup_totals();
    assert(totals.components == 101 && totals.topology == acquired);
    assert(totals.eligible == 100 && totals.eligible_topology == positive);
#if defined(OK_RAM_DIRECTORY_INDEX)
    assert(positive == 8 && acquired == 9);
#else
    assert(positive == 100 && acquired == 101);
#endif
    std::printf("RAM lookup model: eligible=100 topology=%llu\n", static_cast<unsigned long long>(positive));
    auto* tmp = root.lookup("tmp");
    assert(tmp && ram_lookup_totals().components == totals.components);
    assert(fs->lookup("/tmp") == tmp);
    const auto walked = ram_lookup_totals();
    assert(walked.components == totals.components + 1 && walked.eligible == totals.eligible + 1);
#if defined(OK_RAM_DIRECTORY_INDEX)
    assert(walked.topology == totals.topology);
#else
    assert(walked.topology == totals.topology + 1);
#endif
}

#if defined(OK_RAM_DIRECTORY_INDEX)
void mutation_cost()
{
    arm_bkl_checks();
    auto fs = std::make_unique<VirtualFileSystem>();
    assert(fs->mount_shm() && fs->create("/dev/shm/work", NodeType::directory));
    constexpr auto path = "/dev/shm/work/d";
    constexpr auto file = "/dev/shm/work/d/file";
    constexpr auto moved = "/dev/shm/work/d/moved";
    assert(fs->create(path, NodeType::directory));
    assert(!directory_indexes.charged_bytes());
    const auto before = ram_lookup_totals().topology;
    const auto hits = ram_lookups[0].rcu_hits.read();
    u64 last = 0;
    for (int cycle = 0; cycle < 32; ++cycle)
    {
        const auto start = ram_lookup_totals().topology;
        assert(fs->create(file, NodeType::regular));
        assert(fs->rename(file, moved));
        assert(fs->unlink(moved));
        last = ram_lookup_totals().topology - start;
    }
    const auto total = ram_lookup_totals().topology - before;
    std::printf(
        "RAM cold VFS model: cycles=32 lookup_topology=%llu last_cycle=%llu\n",
        static_cast<unsigned long long>(total),
        static_cast<unsigned long long>(last)
    );
    assert(last == 4 && total <= 32 * 4 + 8 * 4 && ram_lookups[0].rcu_hits.read() == hits);
    for (int n = 0; n < 12; ++n)
    {
        char name[48];
        std::snprintf(name, sizeof(name), "%s/entry%d", path, n);
        assert(fs->create(name, NodeType::directory));
    }
    auto& directory = *static_cast<RamNode*>(fs->lookup(path));
    assert(rcu_barrier());
    const auto stable = directory_indexes.charged_bytes();
    assert(stable == 4 * sizeof(RamDirectoryIndex));
    for (int reads : {0, 7, 8})
    {
        constexpr unsigned mutations = 96;
        unsigned builds = 0, invalidations = 0, retirements = 0, siblings = 0;
        u64 rcu_hits = 0, topology = 0;
        for (unsigned i = 0; i < mutations; ++i)
        {
            for (int j = 0; j < reads; ++j)
            {
                lookup(directory, "entry0");
            }
            const auto hits_before = ram_lookups[0].rcu_hits.read();
            const auto before = ram_lookup_totals().topology;
            switch (i % 3)
            {
                case 0:
                    assert(fs->create(file, NodeType::regular));
                    break;
                case 1:
                    assert(fs->rename(file, moved));
                    break;
                default:
                    assert(fs->unlink(moved));
                    break;
            }
            topology += ram_lookup_totals().topology - before;
            rcu_hits += ram_lookups[0].rcu_hits.read() - hits_before;
            assert(!directory.index_.load());
            // A mutation can build and discard a table in the same call.
            const auto charged = directory_indexes.charged_bytes();
            builds += (charged - stable) / sizeof(RamDirectoryIndex);
            for (const auto& index : directory_indexes.objects_)
            {
                if (index.target)
                {
                    assert(index.directory == directory.metadata().attributes.inode);
                    ++invalidations;
                    // All children are distinct. The builder already holds one.
                    unsigned entries = 0;
                    for (auto slot : index.table)
                    {
                        entries += slot != 0;
                    }
                    siblings += entries - 1;
                }
            }
            assert(rcu_barrier());
            retirements += (charged - directory_indexes.charged_bytes()) / sizeof(RamDirectoryIndex);
            assert(directory_indexes.charged_bytes() == stable);
        }
        constexpr double per_mutation = 1.0 / mutations;
        std::printf(
            "RAM churn model: reads=%d mutations=%u per mutation: builds=%.4f invalidations=%.4f "
            "retirements=%.4f sibling_locks=%.4f rcu_hits=%.4f lookup_topology=%.4f\n",
            reads,
            mutations,
            builds * per_mutation,
            invalidations * per_mutation,
            retirements * per_mutation,
            siblings * per_mutation,
            rcu_hits * per_mutation,
            topology * per_mutation
        );
        const unsigned expected = reads == 8 ? 1 : 0;
        assert(builds == expected && invalidations == expected && retirements == expected);
        assert(siblings == 11 * expected && !rcu_hits && topology == 4 * (mutations / 3));
    }
    warm(directory, "entry0");
}

void backoff()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    for (int threshold : {8, 16, 32, 64, 128, 128})
    {
        for (int n = 1; n < threshold; ++n)
        {
            lookup(root, "tmp");
            assert(!root.index_.load());
        }
        lookup(root, "tmp");
        assert(root.index_.load());
        // A mutation probe alone must not cancel backoff.
        assert(fs->create("/tmp", NodeType::regular).code() == StatusCode::already_exists);
        assert(fs->create("/extra", NodeType::regular) && !root.index_.load());
        assert(fs->unlink("/extra"));
    }
    warm(root, "tmp");
    assert(fs->create("/extra", NodeType::regular));
    const auto before = locks();
    warm(root, "tmp");
    assert(locks() == before + 8);
}

void useful_indexes()
{
    {
        auto tree = std::make_unique<VirtualFileSystem>();
        auto& root = *tree->root_;
        const std::string prefix(254, 'x');
        assert(tree->create("/" + prefix + "a", NodeType::directory));
        assert(tree->create("/" + prefix + "b", NodeType::directory));
        auto* first = warm(root, prefix + "a");
        assert(first != lookup(root, prefix + "b"));
        assert(tree->rename("/" + prefix + "a", "/" + prefix + "c"));
        missing(root, prefix + "a");
        assert(lookup(root, prefix + "c") == first);
        for (char c = 'd'; c <= 'z'; ++c)
        {
            assert(tree->create("/" + prefix + c, NodeType::directory));
        }
        for (int i = 0; i < 256; ++i)
        {
            assert(lookup(root, prefix + "c") == first);
        }
        assert(!root.index_.load());
    }
    assert(rcu_barrier());
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    auto reads = [&](int count)
    {
        const auto before = locks();
        for (int i = 0; i < count; ++i)
        {
            lookup(root, "tmp");
        }
        return locks() - before;
    };
    u64 warmup = 0;
    for (int i = 0; i < 4; ++i)
    {
        warmup += reads(1000);
        assert(fs->create("/extra", NodeType::regular) && fs->unlink("/extra"));
        assert(rcu_barrier());
    }
    const auto next = reads(100);
    std::printf(
        "RAM useful index model: 4x1000_topology=%llu next_100_topology=%llu\n",
        static_cast<unsigned long long>(warmup),
        static_cast<unsigned long long>(next)
    );
    assert(warmup == 32 && next == 8);
}

void prime_probe(VirtualFileSystem& fs)
{
    assert(fs.create("/a", NodeType::regular));
    for (int i = 0; i < 7; ++i)
    {
        lookup(*fs.root_, "a");
    }
    assert(!directory_indexes.charged_bytes());
}

void check_probe(const char* operation)
{
    const auto builds = directory_indexes.charged_bytes() / sizeof(RamDirectoryIndex);
    assert(rcu_barrier());
    const auto retired = builds - directory_indexes.charged_bytes() / sizeof(RamDirectoryIndex);
    std::printf("RAM probe model: op=%s builds=%zu retirements=%zu\n", operation, builds, retired);
    assert(!builds && !retired);
}

void link_probe()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    prime_probe(*fs);
    assert(fs->link("/a", "/b"));
    check_probe("link");
    assert(fs->create({}, "/sym", NodeType::symlink, 0777, 0, 0, "/a"));
    assert(fs->link("/sym", "/alias"));
    auto alias = fs->resolve({}, "/alias", FinalComponent::no_follow);
    assert(alias && alias.value().node()->metadata().type == NodeType::symlink);
}

void open_probe()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto scheduler = std::make_unique<sched::Scheduler>();
    driver::ConsoleDriver console;
    auto service = std::make_unique<posix::PosixService>();
    assert(console.start() && service->initialize(*fs, console, *scheduler));
    prime_probe(*fs);
    auto existing = service->open("/a", posix::o_CREAT);
    assert(existing && service->close(existing.value()));
    // Opening an existing file leaves any wasted build for the next change.
    assert(fs->create("/b", NodeType::regular));
    check_probe("O_CREAT");
    auto& root = *fs->root_;
    warm(root, "tmp");
    const auto hits = ram_lookups[0].rcu_hits.read();
    const auto changes = ram_lookups[0].change_hits.read();
    auto fd = service->open("/tmp/fresh", posix::o_CREAT);
    assert(fd && service->close(fd.value()));
    const auto rcu = ram_lookups[0].rcu_hits.read() - hits;
    const auto locked = ram_lookups[0].change_hits.read() - changes;
    std::printf(
        "RAM O_CREAT miss model: rcu_hits=%llu change_hits=%llu\n",
        static_cast<unsigned long long>(rcu),
        static_cast<unsigned long long>(locked)
    );
    assert(!rcu && locked == 1);
    const auto before_exclusive = ram_lookups[0].change_hits.read();
    auto exclusive = service->open("/tmp/once", posix::o_CREAT | posix::o_EXCL);
    assert(exclusive && service->close(exclusive.value()));
    assert(ram_lookups[0].change_hits.read() == before_exclusive + 1);

    auto other = std::make_unique<posix::PosixService>();
    assert(other->initialize(*fs, console, *scheduler));
    std::atomic<unsigned> ready{};
    auto create = [&](posix::PosixService& caller)
    {
        ready.fetch_add(1);
        while (ready.load() != 2)
        {
            std::this_thread::yield();
        }
        auto opened = caller.open("/tmp/race", posix::o_CREAT | posix::o_EXCL);
        if (!opened)
        {
            assert(opened.status().code() == StatusCode::already_exists);
            return false;
        }
        assert(caller.close(opened.value()));
        return true;
    };
    bool won{};
    std::thread peer(
        [&]
        {
            ScopedHostedCpu cpu(1);
            assert(rcu_join());
            won = create(*other);
            assert(rcu_depart());
        }
    );
    const bool local = create(*service);
    peer.join();
    assert(local != won && fs->unlink("/tmp/race"));
    assert(fs->create({}, "/sym", NodeType::symlink, 0777, 0, 0, "/a"));
    assert(service->open("/sym", posix::o_CREAT | posix::o_EXCL).status().code() == StatusCode::already_exists);
    assert(service->open("/sym", posix::o_CREAT | posix::o_NOFOLLOW).status().code() == StatusCode::too_many_symlinks);
    auto followed = service->open("/sym", posix::o_CREAT);
    assert(followed && service->close(followed.value()));
}

void mutations()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    assert(fs->create("/a", NodeType::directory) && fs->create("/b", NodeType::directory));
    assert(fs->create("/a/one", NodeType::regular) && fs->create("/b/two", NodeType::regular));
    auto& a = *static_cast<RamNode*>(fs->lookup("/a"));
    auto& b = *static_cast<RamNode*>(fs->lookup("/b"));
    auto* one = warm(a, "one");
    auto* two = warm(b, "two");
    const auto inode = two->metadata().attributes.inode;
    {
        ScopedHostedCpu cpu(1);
        assert(rcu_join());
        {
            RcuReadGuard reader;
            auto* left = reader.load(a.index_);
            auto* right = reader.load(b.index_);
            {
                ScopedHostedCpu writer(0);
                assert(fs->rename("/a/one", "/b/two"));
                assert(!a.index_.load() && !b.index_.load());
                assert(fs->create("/a/new", NodeType::regular));
                assert(warm(a, "new") == two && two->metadata().attributes.inode != inode);
                assert(warm(b, "two") == one);
                missing(a, "one");
                sched::run_kernel_tasks();
                sched::run_kernel_tasks();
                assert(directory_indexes.charged_bytes() == 4 * sizeof(RamDirectoryIndex));
            }
            assert(!left->try_retain(a, "one") && !right->try_retain(b, "two"));
        }
        assert(rcu_depart());
    }
    assert(rcu_barrier());
    assert(fs->link("/b/two", "/a/alias") && !a.index_.load());
    assert(warm(a, "alias") == one && one->metadata().link_count == 2);
    assert(fs->rename("/a/alias", "/a/moved") && !a.index_.load());
    assert(warm(a, "moved") == one);
    missing(a, "alias");
    auto retained = a.lookup_child_retained("moved");
    assert(retained && fs->unlink("/a/moved") && !a.index_.load());
    missing(a, "moved");
    assert(fs->unlink("/b/two") && !b.index_.load());
    assert(fs->create("/b/file", NodeType::regular));
    assert(warm(b, "file") != one && !retained.value()->metadata().link_count);
    assert(retained.value()->release());
    assert(fs->create("/b/reused", NodeType::regular) && !b.index_.load());
    assert(warm(b, "reused") == one);
    assert(fs->create_readonly_file("/b/file", {}, 0444, true));
    assert(lookup(b, "file")->metadata().mode == mode_for(NodeType::regular, 0444));
    assert(fs->import_archive_directory("/b/archive", 0755) && !b.index_.load());
    assert(warm(b, "archive")->type() == NodeType::directory);
}

void validation()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    auto* node = warm(root, "tmp");
    {
        // A CPU outside the domain cannot borrow the published index.
        ScopedHostedCpu unjoined(1);
        const auto before = locks();
        assert(lookup(root, "tmp") == node && locks() == before + 1);
    }
    {
        RcuReadGuard guard;
        auto* index = guard.load(root.index_);
        root.lock_.lock();
        assert(!index->try_retain(root, "tmp"));
        assert(!RamDirectoryIndex::try_retain_for_change(root, "tmp"));
        root.lock_.unlock();
        node->lock_.lock();
        assert(!index->try_retain(root, "tmp"));
        assert(!RamDirectoryIndex::try_retain_for_change(root, "tmp"));
        node->lock_.unlock();
        ++node->metadata_.attributes.inode;
        assert(!index->try_retain(root, "tmp"));
        assert(!RamDirectoryIndex::try_retain_for_change(root, "tmp"));
        --node->metadata_.attributes.inode;
        ++root.metadata_.attributes.inode;
        assert(!index->try_retain(root, "tmp"));
        --root.metadata_.attributes.inode;
    }
    node->references_ = ~u32{0};
    assert(root.lookup_child_retained("tmp").status().code() == StatusCode::overflow);
    node->references_ = 0;
    assert(fs->mount_shm());
    assert(fs->create("/dev/shm/x", NodeType::regular));
    auto shm = fs->resolve({}, "/dev/shm");
    assert(shm);
    auto* directory = static_cast<RamNode*>(shm.value().node());
    warm(*directory, "x");
    assert(shm.value().release());
    assert(fs->detach_shm() && !directory->index_.load());
}

void reconfiguration()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    assert(fs->create("/dir", NodeType::directory));
    auto* directory = lookup(root, "dir");
    assert(fs->create("/dir/old", NodeType::regular));
    warm(*directory, "old");
    // Model a reader paused across removal, reuse and a new publication.
    ScopedHostedCpu cpu(1);
    assert(rcu_join());
    {
        RcuReadGuard guard;
        auto* old = guard.load(directory->index_);
        {
            ScopedHostedCpu writer(0);
            assert(fs->unlink("/dir/old") && fs->rmdir("/dir"));
            assert(fs->create("/new", NodeType::directory));
            assert(lookup(root, "new") == directory);
            assert(fs->create("/new/file", NodeType::regular));
            for (int i = 0; i < 8; ++i)
            {
                lookup(*directory, "file");
            }
            assert(directory->index_.load());
            assert(fs->create_readonly_file("/new/file", {}, 0400, true));
        }
        assert(!old->try_retain(*directory, "old"));
    }
    assert(rcu_depart());
    ScopedHostedCpu writer(0);
    missing(*directory, "old");
    assert(lookup(*directory, "file")->metadata().mode == mode_for(NodeType::regular, 0400));
}

void pressure()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    {
        ScopedHostedCpu cpu(1);
        assert(rcu_join());
        {
            RcuReadGuard guard;
            ScopedHostedCpu writer(0);
            for (usize n = 0; n < 24; ++n)
            {
                assert(!directory_indexes.under_pressure());
                warm(root, "tmp");
                assert(fs->create("/extra", NodeType::directory));
                assert(fs->rmdir("/extra"));
                sched::run_kernel_tasks();
            }
            assert(directory_indexes.under_pressure());
            assert(directory_indexes.charged_bytes() == 24 * sizeof(RamDirectoryIndex));
            const auto before = locks();
            for (int i = 0; i < 256; ++i)
            {
                assert(lookup(root, "tmp")->type() == NodeType::directory);
            }
            assert(!root.index_.load() && locks() == before + 256);
            assert(directory_indexes.charged_bytes() == 24 * sizeof(RamDirectoryIndex));
            assert(fs->rename("/tmp", "/other"));
            missing(root, "tmp");
            lookup(root, "other");
        }
        assert(rcu_depart());
    }
    assert(rcu_barrier() && !directory_indexes.charged_bytes());
    warm(root, "other");
}

void race()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    assert(fs->create("/tmp/live", NodeType::regular));
    auto& tmp = *static_cast<RamNode*>(fs->lookup("/tmp"));
    auto* live = warm(tmp, "live");
    const auto inode = live->metadata().attributes.inode;
    std::atomic<bool> ready{}, done{};
    std::thread reader(
        [&]
        {
            ScopedHostedCpu cpu(1);
            assert(rcu_join());
            do
            {
                for (auto name : {"live", "alias", "moved"})
                {
                    auto held = tmp.lookup_child_retained(name);
                    if (held)
                    {
                        assert(held.value() == live && held.value()->metadata().attributes.inode == inode);
                        assert(held.value()->release());
                    }
                    else
                    {
                        assert(std::string_view(name) != "live" && held.status().code() == StatusCode::not_found);
                    }
                    rcu_report();
                }
                ready.store(true);
            } while (!done.load());
            assert(rcu_depart());
        }
    );
    while (!ready.load())
    {
        std::this_thread::yield();
    }
    for (int i = 0; i < 2000; ++i)
    {
        assert(fs->link("/tmp/live", "/tmp/alias"));
        assert(fs->rename("/tmp/alias", "/tmp/moved"));
        assert(fs->unlink("/tmp/moved"));
        sched::run_kernel_tasks();
    }
    done.store(true);
    reader.join();
    assert(live->metadata().link_count == 1 && !live->references_);
}

// Replacing renames of two CPUs under an index: a refused or conflicting
// change keeps the index, and the replaced name never goes missing.
void replacement()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    assert(fs->create("/dir", NodeType::directory));
    auto& dir = *static_cast<RamNode*>(fs->lookup("/dir"));
    assert(fs->create("/dir/live", NodeType::regular) && fs->create("/dir/other", NodeType::regular));
    auto* live = warm(dir, "live");
    auto* other = lookup(dir, "other");
    const ResolveContext stranger{.credentials = {1000, 1000}, .check_search = true};
    auto detached = dir.detach_child("live", *other);
    assert(detached && !detached.value() && dir.index_.load());
    assert(!dir.detach_child("live", *live, stranger) && dir.index_.load());
    auto moved = dir.move_child("live", *live, dir, "other", nullptr);
    assert(moved && !moved.value() && dir.index_.load());
    moved = dir.move_child("live", *live, dir, "other", other);
    assert(moved && moved.value() && !dir.index_.load());
    assert(warm(dir, "other") == live);
    missing(dir, "live");
    assert(fs->rename("/dir/other", "/dir/live"));

    std::atomic<int> ready{};
    std::atomic<bool> done{};
    const auto replace = [&](const char* source)
    {
        assert(fs->create(source, NodeType::regular));
        assert(fs->rename(source, "/dir/live"));
    };
    std::thread reader(
        [&]
        {
            ScopedHostedCpu cpu(1);
            assert(rcu_join());
            ready.fetch_add(1);
            do
            {
                // Leave the writers' window open long enough to build an index.
                for (int i = 0; i < 16; ++i)
                {
                    assert(lookup(dir, "live")->type() == NodeType::regular);
                }
                rcu_report();
            } while (!done.load());
            assert(rcu_depart());
        }
    );
    std::thread writer(
        [&]
        {
            ScopedHostedCpu cpu(2);
            assert(rcu_join());
            ready.fetch_add(1);
            do
            {
                replace("/dir/second");
                rcu_report();
            } while (!done.load());
            assert(rcu_depart());
        }
    );
    while (ready.load() != 2)
    {
        std::this_thread::yield();
    }
    for (int i = 0; i < 2000; ++i)
    {
        replace("/dir/first");
        sched::run_kernel_tasks();
    }
    done.store(true);
    reader.join();
    writer.join();
    missing(dir, "first");
    missing(dir, "second");
    assert(lookup(dir, "live")->metadata().link_count == 1 && dir.child_count_ == 1);
}
#endif
} // namespace

// Every change of a RAM node moves the times a Unix program expects to move.
namespace
{
i64 epoch = 100;

struct Times
{
    i64 access{}, modification{}, change{};
    bool operator==(const Times&) const = default;
};

Times times(const RamNode& node)
{
    const auto a = node.metadata().attributes;
    assert(a.has(Attribute::access_time) && a.has(Attribute::modification_time) && a.has(Attribute::change_time));
    assert(a.has(Attribute::blocks512) && a.change.source == TimestampSource::maintained_ram);
    assert(a.access.source == a.change.source && a.modification.source == a.change.source);
    return {a.access.seconds, a.modification.seconds, a.change.seconds};
}

void timestamps()
{
    auto fs = std::make_unique<VirtualFileSystem>();
    auto& root = *fs->root_;
    assert(times(root) == Times{});
    assert(fs->create("/early", NodeType::regular) && times(*lookup(root, "early")) == Times{});
    fs->set_ram_clock(
        [](EpochTimestamp& now)
        {
            now.seconds = epoch;
            now.nanoseconds = 7;
            return true;
        }
    );
    assert(fs->create("/a", NodeType::directory) && fs->create("/b", NodeType::directory));
    auto &a = *lookup(root, "a"), &b = *lookup(root, "b");
    assert((times(root) == Times{0, 100, 100} && times(a) == Times{100, 100, 100}));
    epoch = 101;
    assert(fs->create("/a/file", NodeType::regular));
    auto& file = *lookup(a, "file");
    assert((times(a) == Times{100, 101, 101} && times(file) == Times{101, 101, 101}));
    epoch = 102;
    const std::array data{std::byte{1}, std::byte{2}};
    assert(file.write(0, data) && (times(file) == Times{101, 102, 102}));
    epoch = 103;
    assert(file.write(0, {}) && (times(file) == Times{101, 102, 102})); // Nothing written.
    assert(file.append(data) && (times(file) == Times{101, 103, 103}));
    epoch = 104;
    assert(file.truncate(1) && (times(file) == Times{101, 104, 104}));
    epoch = 105;
    assert(file.chmod(0600) && (times(file) == Times{101, 104, 105}));
    epoch = 106;
    assert(file.chown(5, 6) && (times(file) == Times{101, 104, 106}));
    epoch = 107;
    assert(fs->link("/a/file", "/b/alias"));
    assert((times(file) == Times{101, 104, 107} && times(b) == Times{100, 107, 107}));
    epoch = 108;
    assert(fs->rename("/a/file", "/b/moved"));
    assert((times(file) == Times{101, 104, 108} && times(a) == Times{100, 108, 108} && times(b) == times(a)));
    epoch = 109;
    assert(fs->unlink("/b/alias") && (times(file) == Times{101, 104, 109} && times(b) == Times{100, 109, 109}));
    epoch = 110;
    using Kind = TimestampChange::Kind;
    assert(file.set_times({Kind::value, -5, 9}, {}) && (times(file) == Times{-5, 104, 110}));
    epoch = 111;
    assert(file.set_times({}, {Kind::now}) && (times(file) == Times{-5, 111, 111}));
    assert(!file.set_times({Kind::value, 1, 1000000000}, {Kind::now}) && (times(file) == Times{-5, 111, 111}));
    assert(file.metadata().attributes.modification.nanoseconds == 7);
    // Another file in the place of a removed one starts with its own times.
    assert(fs->unlink("/b/moved"));
    epoch = 112;
    assert(fs->create("/b/next", NodeType::regular) && (times(*lookup(b, "next")) == Times{112, 112, 112}));
}
} // namespace

int main()
{
    timestamps();
#if defined(OK_RAM_DIRECTORY_INDEX)
    for (auto test :
         {namespace_cost,
          large_directory,
          walk_cost,
          mutations,
          validation,
          reconfiguration,
          pressure,
          backoff,
          race,
          replacement,
          counters,
          mutation_cost,
          useful_indexes,
          link_probe,
          open_probe})
    {
        test();
        assert(rcu_barrier() && !directory_indexes.charged_bytes());
    }
    static_assert(directory_indexes.max_charge == 32 * sizeof(RamDirectoryIndex));
    static_assert(directory_indexes.max_charge < sizeof(directory_indexes) && sizeof(directory_indexes) <= 128 * 1024);
    std::printf(
        "RAM directory model: node=%zu index=%zu max_charge=%zu pool=%zu pass\n",
        sizeof(RamNode),
        sizeof(RamDirectoryIndex),
        directory_indexes.max_charge,
        sizeof(directory_indexes)
    );
#else
    namespace_cost();
    large_directory();
    walk_cost();
    counters();
#endif
    assert(!lock_violation_count(0) && !lock_violation_count(1) && !lock_violation_count(2));
}
