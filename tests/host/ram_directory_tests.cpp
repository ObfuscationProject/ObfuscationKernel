// Simulated CPUs. Private access lets the model stop a lookup after its acquire load.
#include "../../src/fs/ram_directory.hpp"
#include "../../src/fs/ram_lookup_stats.hpp"
#include "ok/sched/kernel_task_loop.hpp"

#include <cassert>
#include <cstdio>
#include <memory>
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
    for (int n = 0; n < 12; ++n)
    {
        char name[48];
        std::snprintf(name, sizeof(name), "%s/entry%d", path, n);
        assert(fs->create(name, NodeType::directory));
    }
    assert(!directory_indexes.charged_bytes());
    for (int i = 0; i < 16; ++i)
    {
        assert(fs->stat(path));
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
        assert(fs->create("/extra", NodeType::regular) && !root.index_.load());
        assert(fs->unlink("/extra"));
    }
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
#endif
} // namespace

int main()
{
#if defined(OK_RAM_DIRECTORY_INDEX)
    for (auto test : {mutations, validation, reconfiguration, pressure, backoff, race, counters, mutation_cost})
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
    counters();
#endif
    assert(!lock_violation_count(0) && !lock_violation_count(1) && !lock_violation_count(2));
}
