// Races between CPUs over the names of the RAM file systems (/tmp, /run and
// /dev/shm): creation, removal, rename, hard links and enumeration.
//
// The kernel sources are built with -finstrument-functions, so a test can stop
// one CPU at the entry or the exit of a kernel function and let another CPU
// act exactly there. A randomized test then runs three CPUs over a few names
// and looks for a serial order of its operations that gives the same results.
// Host threads stand in for CPUs (scope=model): no guest or hardware SMP.
#include "ok/fs/vfs.hpp"
#include "race_coverage.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace ok;
using namespace ok::fs;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x);                                                       \
            std::_Exit(1);                                                                                             \
        }                                                                                                              \
    } while (false)

// The address GCC names to the hooks below. A constant expression, so that it
// is the function's own for a virtual one as well.
#define ADDRESS(member) reinterpret_cast<void*>(&member)

namespace
{
struct Stop
{
    void* function{};
    bool exit{};
    std::function<void()> action{};
};

// The stops of this thread, in the order it reaches them.
thread_local std::vector<Stop> stops;
thread_local bool in_hook{};
// Not 0: give up the host CPU at random points, most often between the checks
// of a namespace operation and its commit.
thread_local u64 disturbance{};
// Waits for a lock each CPU has done, one per turn of a spin loop.
std::array<std::atomic<u64>, smp::max_cpus> spins{};

void passed(void* function, bool exit)
{
    if (in_hook)
    {
        return;
    }
    in_hook = true;
    if (!exit && function == ADDRESS(arch::ArchOperations::spin_pause))
    {
        spins[smp::current_cpu()].fetch_add(1);
    }
    if (disturbance)
    {
        disturbance = disturbance * 6364136223846793005ull + 1442695040888963407ull;
        const bool commit = function == ADDRESS(RamNode::attach_child) || function == ADDRESS(RamNode::detach_child)
                            || function == ADDRESS(RamNode::move_child);
        const auto chance = (disturbance >> 33) % 64;
        if (commit && chance < 24)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(chance * 4));
        }
        else if (chance == 0)
        {
            std::this_thread::yield();
        }
    }
    if (!stops.empty() && stops.front().function == function && stops.front().exit == exit)
    {
        const auto action = std::move(stops.front().action);
        stops.erase(stops.begin());
        // The action's own kernel calls stop nowhere.
        const auto later = std::exchange(stops, {});
        action();
        stops = later;
    }
    in_hook = false;
}
} // namespace

extern "C" void __cyg_profile_func_enter(void* function, void*)
{
    passed(function, false);
}

extern "C" void __cyg_profile_func_exit(void* function, void*)
{
    passed(function, true);
}

namespace
{
constexpr Credentials user{1000, 1000};

// What another CPU does while this one is stopped at a point without a lock.
void at(void* function, bool exit, std::function<void()> action)
{
    stops.push_back(
        {function,
         exit,
         [action = std::move(action)]
         {
             const smp::ScopedHostedCpu other{2};
             action();
         }}
    );
}

template <typename Ready>
void wait_for(Ready ready, const char* what)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!ready())
    {
        if (std::chrono::steady_clock::now() > deadline)
        {
            std::fprintf(stderr, "FAIL %s\n", what);
            std::_Exit(1);
        }
        std::this_thread::yield();
    }
}

ResolveContext as_user()
{
    return {.credentials = user, .check_search = true};
}

struct Fixture
{
    std::unique_ptr<VirtualFileSystem> storage{std::make_unique<VirtualFileSystem>()};
    VirtualFileSystem& vfs{*storage};
    usize free_nodes{};

    Fixture()
    {
        CHECK(vfs.mount_shm());
        CHECK(vfs.chmod("/tmp", 01777));
        free_nodes = vfs.ram_statistics(false).free_files;
    }

    // Every node a test made is free again, and no lock was taken out of order.
    ~Fixture()
    {
        CHECK(stops.empty());
        CHECK(vfs.ram_statistics(false).free_files == free_nodes);
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            CHECK(smp::lock_violation_count(cpu) == 0);
        }
    }

    // The inode under a name, 0 for none. Never a borrowed lookup: that would
    // keep the node's slot from being used again.
    u64 inode(std::string_view path)
    {
        auto found = vfs.resolve({}, path, FinalComponent::no_follow);
        return found ? found.value().node()->metadata().attributes.inode : 0;
    }

    u64 make(std::string_view path, u32 uid = 0)
    {
        auto made = vfs.create_file({}, path, 0644, uid, uid, false);
        CHECK(made);
        return made.value().node()->metadata().attributes.inode;
    }
};

// Finding 5: the new name is removed, and the next file made, before the
// creator returns. The creator must keep its own file.
void created_file_is_held()
{
    for (const std::string directory : {"/tmp", "/dev/shm"})
    {
        Fixture f;
        const auto x = directory + "/x", y = directory + "/y";
        u64 next{};
        at(ADDRESS(RamNode::attach_child),
           true,
           [&]
           {
               CHECK(f.vfs.unlink(x));
               next = f.make(y);
           });
        {
            auto made = f.vfs.create_file({}, x, 0644, 0, 0, false);
            CHECK(made && next);
            const auto metadata = made.value().node()->metadata();
            CHECK(metadata.attributes.inode != next && metadata.link_count == 0);
            CHECK(f.inode(y) == next);
        }
        CHECK(f.vfs.unlink(y));
        // A creation that names no node succeeded all the same.
        at(ADDRESS(RamNode::attach_child), true, [&] { CHECK(f.vfs.rmdir(x)); });
        CHECK(f.vfs.create(x, NodeType::directory));
        at(ADDRESS(RamNode::attach_child), true, [&] { CHECK(f.vfs.unlink(x)); });
        CHECK(f.vfs.create({}, x, NodeType::symlink, 0777, 0, 0, "y"));
    }
}

// Finding 6: the name has another node when the removal commits.
void removal_changes_the_checked_node()
{
    auto* const detach = ADDRESS(RamNode::detach_child);
    Fixture f;
    const auto file = f.make("/tmp/a");
    at(detach,
       false,
       [&]
       {
           CHECK(f.vfs.rename("/tmp/a", "/tmp/b"));
           CHECK(f.vfs.create("/tmp/a", NodeType::directory));
       });
    CHECK(f.vfs.unlink("/tmp/a").code() == StatusCode::is_directory);
    CHECK(f.inode("/tmp/a") && f.inode("/tmp/b") == file);
    // The other way round, and a directory that is not empty any more.
    at(detach,
       false,
       [&]
       {
           CHECK(f.vfs.rmdir("/tmp/a"));
           CHECK(f.vfs.rename("/tmp/b", "/tmp/a"));
       });
    CHECK(f.vfs.rmdir("/tmp/a").code() == StatusCode::not_directory);
    CHECK(f.inode("/tmp/a") == file);
    CHECK(f.vfs.create("/tmp/d", NodeType::directory));
    at(detach, false, [&] { f.make("/tmp/d/f"); });
    CHECK(f.vfs.rmdir("/tmp/d").code() == StatusCode::not_empty);
    CHECK(f.vfs.unlink("/tmp/d/f") && f.vfs.rmdir("/tmp/d"));
    // Removed by the other CPU; replaced by an equal file, which then goes.
    at(detach, false, [&] { CHECK(f.vfs.unlink("/tmp/a")); });
    CHECK(f.vfs.unlink("/tmp/a").code() == StatusCode::not_found);
    f.make("/tmp/a");
    at(detach,
       false,
       [&]
       {
           CHECK(f.vfs.unlink("/tmp/a"));
           f.make("/tmp/a");
       });
    CHECK(f.vfs.unlink("/tmp/a") && !f.inode("/tmp/a"));
    // /tmp is sticky: a user removes their own file, never the root file that
    // took its name after the check.
    f.make("/tmp/a", user.uid);
    u64 foreign{};
    at(detach,
       false,
       [&]
       {
           CHECK(f.vfs.unlink("/tmp/a"));
           foreign = f.make("/tmp/a");
       });
    CHECK(f.vfs.remove(as_user(), "/tmp/a", false).code() == StatusCode::permission);
    CHECK(foreign && f.inode("/tmp/a") == foreign);
    CHECK(f.vfs.unlink("/tmp/a"));
}

// Finding 6 for rename: its source or its target changes after the checks.
void rename_changes_the_checked_nodes()
{
    auto* const move = ADDRESS(RamNode::move_child);
    Fixture f;
    const auto rename = [&](std::string_view from, std::string_view to)
    { return f.vfs.rename(as_user(), from, as_user(), to); };
    // A file cannot inherit the trailing slash check of the directory it replaces.
    for (bool slash_on_source : {false, true})
    {
        CHECK(f.vfs.create("/tmp/d", NodeType::directory));
        u64 replacement{};
        at(move,
           false,
           [&]
           {
               CHECK(f.vfs.rmdir("/tmp/d"));
               replacement = f.make("/tmp/d");
           });
        CHECK(
            f.vfs.rename(slash_on_source ? "/tmp/d/" : "/tmp/d", slash_on_source ? "/tmp/e" : "/tmp/e/").code()
            == StatusCode::not_directory
        );
        CHECK(replacement && f.inode("/tmp/d") == replacement && !f.inode("/tmp/e"));
        CHECK(f.vfs.unlink("/tmp/d"));
    }
    // A root file takes the source's name.
    const auto own = f.make("/tmp/a", user.uid);
    u64 foreign{};
    at(move,
       false,
       [&]
       {
           CHECK(f.vfs.rename("/tmp/a", "/tmp/b"));
           foreign = f.make("/tmp/a");
       });
    CHECK(rename("/tmp/a", "/tmp/c").code() == StatusCode::permission);
    CHECK(f.inode("/tmp/a") == foreign && f.inode("/tmp/b") == own && !f.inode("/tmp/c"));
    // A root file appears under the free destination name.
    at(move, false, [&] { CHECK(f.vfs.rename("/tmp/a", "/tmp/c")); });
    CHECK(rename("/tmp/b", "/tmp/c").code() == StatusCode::permission);
    CHECK(f.inode("/tmp/c") == foreign && f.inode("/tmp/b") == own);
    CHECK(f.vfs.unlink("/tmp/c"));
    // A root file replaces the user's own at the destination.
    f.make("/tmp/c", user.uid);
    at(move,
       false,
       [&]
       {
           CHECK(f.vfs.unlink("/tmp/c"));
           foreign = f.make("/tmp/c");
       });
    CHECK(rename("/tmp/b", "/tmp/c").code() == StatusCode::permission);
    CHECK(f.inode("/tmp/c") == foreign);
    // What is allowed after the change still happens, once.
    CHECK(f.vfs.unlink("/tmp/c"));
    f.make("/tmp/c", user.uid);
    at(move, false, [&] { CHECK(f.vfs.unlink("/tmp/c")); });
    at(move, false, [] {}); // The now absent target must have been checked again.
    CHECK(rename("/tmp/b", "/tmp/c"));
    CHECK(stops.empty());
    CHECK(f.inode("/tmp/c") == own && !f.inode("/tmp/b"));
    at(move, false, [&] { CHECK(f.vfs.unlink("/tmp/c")); });
    CHECK(rename("/tmp/c", "/tmp/d").code() == StatusCode::not_found);
}

void mounted_rename_checks_both_entries()
{
    Fixture f;
    auto parent = f.vfs.resolve({}, "/tmp");
    auto outer = std::make_unique<VirtualFileSystem>();
    CHECK(parent && outer->mount("/tmp", *parent.value().node()));
    const auto rename = [&] { return outer->rename(as_user(), "/tmp/a", as_user(), "/tmp/b"); };
    // Stop after the outer VFS's sticky checks, before the provider commits.
    auto* checked = ADDRESS(VirtualFileSystem::protects_mount);
    f.make("/tmp/a", user.uid);
    u64 foreign{};
    at(checked,
       true,
       [&]
       {
           CHECK(f.vfs.unlink("/tmp/a"));
           foreign = f.make("/tmp/a");
       });
    CHECK(rename().code() == StatusCode::permission);
    CHECK(foreign && f.inode("/tmp/a") == foreign && !f.inode("/tmp/b"));
    CHECK(f.vfs.unlink("/tmp/a"));
    const auto own = f.make("/tmp/a", user.uid);
    at(checked, true, [&] { foreign = f.make("/tmp/b"); });
    CHECK(rename().code() == StatusCode::permission);
    CHECK(f.inode("/tmp/a") == own && f.inode("/tmp/b") == foreign);
    CHECK(f.vfs.unlink("/tmp/b"));
    f.make("/tmp/b", user.uid);
    at(checked, true, [] {});
    at(checked,
       true,
       [&]
       {
           CHECK(f.vfs.unlink("/tmp/b"));
           foreign = f.make("/tmp/b");
       });
    CHECK(rename().code() == StatusCode::permission);
    CHECK(f.inode("/tmp/a") == own && f.inode("/tmp/b") == foreign);
    CHECK(f.vfs.unlink("/tmp/b"));
    at(checked, true, [&] { CHECK(f.vfs.chmod("/tmp", 0755)); });
    CHECK(rename().code() == StatusCode::denied);
    CHECK(f.vfs.chmod("/tmp", 01777) && rename());
    CHECK(!f.inode("/tmp/a") && f.inode("/tmp/b") == own && f.vfs.unlink("/tmp/b"));
}

void parent_access_at_commit()
{
    Fixture f;
    auto& vfs = f.vfs;
    CHECK(vfs.create({}, "/tmp/d", NodeType::directory, 0777, 0, 0));
    const auto file = f.make("/tmp/d/a");
    const auto revoke = [&] { CHECK(vfs.chmod("/tmp/d", 0755)); };
    const auto restore = [&] { CHECK(vfs.chmod("/tmp/d", 0777)); };
    at(ADDRESS(RamNode::detach_child), false, revoke);
    CHECK(vfs.remove(as_user(), "/tmp/d/a", false).code() == StatusCode::denied);
    restore();
    at(ADDRESS(RamNode::attach_child), false, revoke);
    CHECK(vfs.create(as_user(), "/tmp/d/b", NodeType::regular, 0644, user.uid, user.gid).code() == StatusCode::denied);
    restore();
    at(ADDRESS(RamNode::link_checked), false, revoke);
    CHECK(vfs.link(as_user(), "/tmp/d/a", as_user(), "/tmp/d/b").code() == StatusCode::denied);
    restore();
    at(ADDRESS(RamNode::move_child), false, revoke);
    CHECK(vfs.rename(as_user(), "/tmp/d/a", as_user(), "/tmp/b").code() == StatusCode::denied);
    restore();
    const auto own = f.make("/tmp/c", user.uid);
    at(ADDRESS(RamNode::move_child), false, revoke);
    CHECK(vfs.rename(as_user(), "/tmp/c", as_user(), "/tmp/d/b").code() == StatusCode::denied);
    restore();
    at(ADDRESS(RamNode::move_child), false, [&] { CHECK(vfs.chmod("/tmp/d", 01777)); });
    CHECK(vfs.rename(as_user(), "/tmp/c", as_user(), "/tmp/d/a").code() == StatusCode::permission);
    at(ADDRESS(RamNode::move_child), false, [&] { CHECK(vfs.chown("/tmp/c", 0, 0)); });
    CHECK(vfs.rename(as_user(), "/tmp/c", as_user(), "/tmp/b").code() == StatusCode::permission);
    CHECK(f.inode("/tmp/d/a") == file && f.inode("/tmp/c") == own);
    CHECK(!f.inode("/tmp/b") && !f.inode("/tmp/d/b"));
    CHECK(vfs.unlink("/tmp/c") && vfs.unlink("/tmp/d/a") && vfs.rmdir("/tmp/d"));
}

void fifth_attempt_excludes_changes()
{
    enum class Call
    {
        remove,
        rename,
        mounted,
        direct
    };
    for (auto call : {Call::remove, Call::rename, Call::mounted, Call::direct})
    {
        Fixture f;
        auto parent = f.vfs.resolve({}, "/tmp");
        CHECK(parent);
        auto& directory = *parent.value().node();
        std::unique_ptr<VirtualFileSystem> outer;
        if (call == Call::mounted)
        {
            outer = std::make_unique<VirtualFileSystem>();
            CHECK(outer->mount("/tmp", directory));
        }
        auto* commit = call == Call::remove ? ADDRESS(RamNode::detach_child) : ADDRESS(RamNode::move_child);
        auto source = f.make("/tmp/a");
        for (usize i = 0; i < 4; ++i)
        {
            at(commit,
               false,
               [&]
               {
                   CHECK(f.vfs.unlink("/tmp/a"));
                   source = f.make("/tmp/a");
               });
        }
        const auto next = f.make("/tmp/next");
        std::atomic<bool> done{};
        std::thread writer;
        stops.push_back(
            {commit,
             false,
             [&]
             {
                 spins[2] = 0;
                 writer = std::thread(
                     [&]
                     {
                         const smp::ScopedHostedCpu cpu{2};
                         CHECK(f.vfs.rename("/tmp/next", "/tmp/a"));
                         done = true;
                     }
                 );
                 wait_for([&] { return done || spins[2] > 0; }, "competing rename did not reach the gate");
                 CHECK(!done);
             }}
        );
        if (call == Call::remove)
        {
            CHECK(f.vfs.unlink("/tmp/a"));
        }
        else if (call == Call::rename)
        {
            CHECK(f.vfs.rename("/tmp/a", "/tmp/b"));
        }
        else if (call == Call::mounted)
        {
            CHECK(outer->rename("/tmp/a", "/tmp/b"));
        }
        else
        {
            CHECK(directory.rename("a", directory, "b"));
        }
        CHECK(writer.joinable());
        writer.join();
        CHECK(f.inode("/tmp/a") == next && f.vfs.unlink("/tmp/a"));
        if (call != Call::remove)
        {
            CHECK(f.inode("/tmp/b") == source && f.vfs.unlink("/tmp/b"));
        }
    }
}

// Finding 7: P is enumerated while a rename moves an entry of P into its
// subdirectory C, whose lock comes first in address order.
void enumeration_and_rename_finish()
{
    Fixture f;
    CHECK(f.vfs.create("/tmp/C", NodeType::directory));
    CHECK(f.vfs.create("/tmp/P", NodeType::directory));
    f.make("/tmp/P/skip");
    CHECK(f.vfs.rename("/tmp/C", "/tmp/P/C"));
    const auto file = f.make("/tmp/P/f");
    auto parent = f.vfs.resolve({}, "/tmp/P"), child = f.vfs.resolve({}, "/tmp/P/C");
    CHECK(parent && child && child.value().node() < parent.value().node());
    std::atomic<bool> ready{}, go{}, done{}, listed{};
    std::thread renamer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            stops.push_back(
                {ADDRESS(RamNode::move_child),
                 false,
                 [&]
                 {
                     ready = true;
                     wait_for([&] { return go.load(); }, "the enumeration did not start");
                     spins[2] = 0;
                 }}
            );
            CHECK(f.vfs.rename("/tmp/P/f", "/tmp/P/C/f"));
            done = true;
        }
    );
    std::thread lister(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            wait_for([&] { return ready.load(); }, "the rename did not start");
            stops.push_back(
                {ADDRESS(RamNode::metadata),
                 false,
                 [&]
                 {
                     // Inside the enumeration: wait until the rename waits too.
                     go = true;
                     wait_for([&] { return spins[2] > 0 || done; }, "the rename did not reach its locks");
                 }}
            );
            auto listing = parent.value().node()->list_from(1);
            CHECK(listing && listing.value().count == 2);
            const auto& entries = listing.value().entries;
            CHECK(entries[0].name.view() == "C" && entries[0].metadata.type == NodeType::directory);
            CHECK(entries[1].name.view() == "f" && entries[1].metadata.attributes.inode == file);
            listed = true;
        }
    );
    wait_for([&] { return done && listed; }, "enumeration and rename wait for each other");
    renamer.join();
    lister.join();
    CHECK(f.inode("/tmp/P/C/f") == file);
    CHECK(f.vfs.unlink("/tmp/P/skip"));
    CHECK(f.vfs.unlink("/tmp/P/C/f") && f.vfs.rmdir("/tmp/P/C") && f.vfs.rmdir("/tmp/P"));
}

// Finding 8: the parent is removed between its check and the new entry.
void nothing_is_created_in_a_removed_directory()
{
    for (const std::string parent : {"/tmp/P", "/dev/shm/P"})
    {
        for (const auto type : {NodeType::regular, NodeType::directory, NodeType::symlink, NodeType::socket})
        {
            Fixture f;
            CHECK(f.vfs.create(parent, NodeType::directory));
            auto held = f.vfs.resolve({}, parent);
            CHECK(held);
            const bool shm = parent.starts_with("/dev/shm/");
            const auto before = f.vfs.ram_statistics(shm);
            at(ADDRESS(RamNode::attach_child), false, [&] { CHECK(f.vfs.rmdir(parent)); });
            CHECK(f.vfs.create({}, parent + "/C", type, 0755, 0, 0, "target").code() == StatusCode::not_found);
            CHECK(held.value().node()->metadata().link_count == 0);
            CHECK(held.value().node()->list_from(0).value().count == 0);
            const auto after = f.vfs.ram_statistics(shm);
            CHECK(after.free_files == before.free_files && after.free_blocks == before.free_blocks);
        }
    }
}

// Finding 9: a creation loses its name to another CPU and gives its node up.
// A CPU that holds the node's lock must not see the link count change.
void a_failed_creation_takes_the_lock()
{
    Fixture f;
    u64 winner{};
    std::atomic<bool> locked{}, finished{};
    std::thread observer;
    at(ADDRESS(RamNode::attach_child), false, [&] { winner = f.make("/tmp/x"); });
    stops.push_back(
        {ADDRESS(RamNode::attach_child),
         true,
         [&]
         {
             RamNode* lost{};
             for (auto& node : f.vfs.nodes_)
             {
                 if (node.used_ && node.name_.view() == "x" && node.metadata_.link_count
                     && node.metadata_.attributes.inode != winner)
                 {
                     lost = &node;
                 }
             }
             CHECK(lost);
             observer = std::thread(
                 [&, lost]
                 {
                     const smp::ScopedHostedCpu cpu{2};
                     const smp::ScopedSpinLock guard(lost->lock_);
                     spins[1] = 0;
                     locked = true;
                     wait_for([&] { return spins[1] > 0 || finished; }, "the creation did not finish");
                     CHECK(lost->metadata_.link_count == 1);
                 }
             );
             wait_for([&] { return locked.load(); }, "the observer did not start");
         }}
    );
    {
        const smp::ScopedHostedCpu cpu{1};
        CHECK(f.vfs.create("/tmp/x", NodeType::regular).code() == StatusCode::already_exists);
        finished = true;
    }
    observer.join();
    CHECK(f.inode("/tmp/x") == winner && f.vfs.unlink("/tmp/x"));
}

// ---- The randomized test ------------------------------------------------

struct Entry
{
    char name{};
    u64 inode{};
    bool operator==(const Entry&) const = default;
};

enum class Kind : u8
{
    create,
    mkdir,
    unlink,
    rmdir,
    rename,
    link,
    symlink,
    lookup,
    nested,
    follow,
    list,
    links
};

// A hard link or a nested path can keep the first lookup across a rename.
struct Operation
{
    Kind kind{};
    u64 from{}, to{}; // Inodes of the directories.
    char name{}, new_name{};
    u64 start{}, end{};
    StatusCode code{};
    u64 result{}; // An inode, or a link count.
    std::vector<Entry> entries{};
};

struct ModelNode
{
    bool directory{};
    u32 links{};
    u64 parent{};
    std::vector<Entry> entries{};
    bool symlink{};
};

struct Model
{
    std::map<u64, ModelNode> nodes{};

    u64 find(u64 directory, char name) const
    {
        for (const auto& entry : nodes.at(directory).entries)
        {
            if (entry.name == name)
            {
                return entry.inode;
            }
        }
        return 0;
    }

    void add(u64 directory, char name, u64 inode)
    {
        nodes.at(directory).entries.push_back({name, inode});
        if (nodes.at(inode).directory)
        {
            ++nodes.at(directory).links;
            nodes.at(inode).parent = directory;
        }
    }

    void remove(u64 directory, char name)
    {
        const auto inode = find(directory, name);
        std::erase_if(nodes.at(directory).entries, [&](const Entry& entry) { return entry.name == name; });
        auto& node = nodes.at(inode);
        nodes.at(directory).links -= node.directory;
        node.links = node.directory ? 0 : node.links - 1;
    }

    StatusCode rename(const Operation& op)
    {
        const auto source = find(op.from, op.name), target = find(op.to, op.new_name);
        if (!source || !nodes.at(op.to).links)
        {
            return StatusCode::not_found;
        }
        if (source == target)
        {
            return StatusCode::ok;
        }
        const bool directory = nodes.at(source).directory;
        for (auto at = op.to; at && directory; at = nodes.at(at).parent)
        {
            if (at == source)
            {
                return StatusCode::invalid_argument;
            }
        }
        if (target && directory != nodes.at(target).directory)
        {
            return directory ? StatusCode::not_directory : StatusCode::is_directory;
        }
        if (target && !nodes.at(target).entries.empty())
        {
            return StatusCode::not_empty;
        }
        if (target)
        {
            remove(op.to, op.new_name);
        }
        auto& entries = nodes.at(op.from).entries;
        const auto entry = std::ranges::find(entries, op.name, &Entry::name);
        if (op.from == op.to)
        {
            entry->name = op.new_name;
            return StatusCode::ok;
        }
        entries.erase(entry);
        nodes.at(op.from).links -= directory;
        add(op.to, op.new_name, source);
        return StatusCode::ok;
    }

    // Keep the first result in source while another step can interleave.
    bool step(const Operation& op, u64& source, bool& more)
    {
        const auto& directory = nodes.at(op.from);
        const auto found = op.kind == Kind::list || op.kind == Kind::links ? 0 : find(op.from, op.name);
        switch (op.kind)
        {
            case Kind::create:
            case Kind::mkdir:
            case Kind::symlink:
                if (!directory.links || found)
                {
                    return op.code == (found ? StatusCode::already_exists : StatusCode::not_found);
                }
                if (op.code != StatusCode::ok || nodes.contains(op.result))
                {
                    return false;
                }
                nodes[op.result] =
                    {op.kind == Kind::mkdir, op.kind == Kind::mkdir ? 2u : 1u, 0, {}, op.kind == Kind::symlink};
                add(op.from, op.name, op.result);
                return true;
            case Kind::unlink:
            case Kind::rmdir:
            {
                const auto expected =
                    !found ? StatusCode::not_found
                    : nodes.at(found).directory != (op.kind == Kind::rmdir)
                        ? (op.kind == Kind::rmdir ? StatusCode::not_directory : StatusCode::is_directory)
                    : !nodes.at(found).entries.empty() ? StatusCode::not_empty
                                                       : StatusCode::ok;
                if (expected == StatusCode::ok)
                {
                    remove(op.from, op.name);
                }
                return op.code == expected;
            }
            case Kind::rename:
                return rename(op) == op.code;
            case Kind::link:
                if (!source)
                {
                    if (!found)
                    {
                        return op.code == StatusCode::not_found;
                    }
                    if (nodes.at(found).directory)
                    {
                        return op.code == StatusCode::permission;
                    }
                    source = found;
                    more = true;
                    return true;
                }
                {
                    const bool gone = !nodes.at(op.to).links || !nodes.at(source).links;
                    const bool taken = find(op.to, op.new_name) != 0;
                    if (gone || taken)
                    {
                        return (gone && op.code == StatusCode::not_found)
                               || (taken && op.code == StatusCode::already_exists);
                    }
                    ++nodes.at(source).links;
                    add(op.to, op.new_name, source);
                    return op.code == StatusCode::ok;
                }
            case Kind::nested:
                if (!source)
                {
                    if (!found)
                    {
                        return op.code == StatusCode::not_found;
                    }
                    const auto& first = nodes.at(found);
                    if (!first.directory && !first.symlink)
                    {
                        return op.code == StatusCode::not_directory;
                    }
                    // All symlinks point to "." in the directory of the lookup.
                    source = first.symlink ? op.from : found;
                    more = true;
                    return true;
                }
                {
                    const auto child = find(source, op.new_name);
                    return child ? op.code == StatusCode::ok && op.result == child : op.code == StatusCode::not_found;
                }
            case Kind::lookup:
            case Kind::follow:
                if (!found)
                {
                    return op.code == StatusCode::not_found;
                }
                return op.code == StatusCode::ok
                       && op.result == (op.kind == Kind::follow && nodes.at(found).symlink ? op.from : found);
            case Kind::list:
                return op.code == StatusCode::ok && op.entries == directory.entries;
            case Kind::links:
                return op.result == directory.links;
        }
        return false;
    }
};

constexpr usize cpus = 3;
// One history per CPU, and the final state as read when all are done.
using History = std::array<std::vector<Operation>, cpus + 1>;

// Depth-first search for a serial order in which every operation gives the
// result it gave. It keeps the order of operations that did not overlap.
struct Search
{
    const History& history;
    std::unordered_set<std::string> seen{};

    struct State
    {
        Model model{};
        std::array<usize, cpus + 1> done{};
        std::array<u64, cpus + 1> sources{};
    };

    static std::string key(const State& state)
    {
        std::string text;
        const auto put = [&](u64 value) { text.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
        for (usize cpu = 0; cpu <= cpus; ++cpu)
        {
            put(state.done[cpu]);
            put(state.sources[cpu]);
        }
        for (const auto& [inode, node] : state.model.nodes)
        {
            put(inode);
            put(node.directory);
            put(node.symlink);
            put(node.parent);
            put(node.links);
            put(node.entries.size());
            for (const auto& entry : node.entries)
            {
                put(static_cast<u64>(entry.name));
                put(entry.inode);
            }
        }
        return text;
    }

    bool run(const State& state)
    {
        if (!seen.insert(key(state)).second)
        {
            return false;
        }
        bool complete = true;
        u64 first_end = ~u64{0};
        for (usize cpu = 0; cpu <= cpus; ++cpu)
        {
            if (state.done[cpu] < history[cpu].size())
            {
                complete = false;
                first_end = std::min(first_end, history[cpu][state.done[cpu]].end);
            }
        }
        for (usize cpu = 0; cpu <= cpus; ++cpu)
        {
            if (state.done[cpu] == history[cpu].size() || history[cpu][state.done[cpu]].start > first_end)
            {
                continue;
            }
            auto next = state;
            bool more = false;
            if (!next.model.step(history[cpu][next.done[cpu]], next.sources[cpu], more))
            {
                continue;
            }
            if (!more)
            {
                ++next.done[cpu];
                next.sources[cpu] = 0;
            }
            if (run(next))
            {
                return true;
            }
        }
        return complete;
    }
};

class Barrier
{
public:
    void wait()
    {
        std::unique_lock guard(mutex_);
        const auto turn = turn_;
        if (++arrived_ == cpus + 1)
        {
            arrived_ = 0;
            ++turn_;
            condition_.notify_all();
            return;
        }
        condition_.wait(guard, [&] { return turn != turn_; });
    }

private:
    std::mutex mutex_{};
    std::condition_variable condition_{};
    usize arrived_{};
    u64 turn_{};
};

struct RandomRun
{
    Fixture f{};
    VirtualFileSystem& vfs{f.vfs};
    std::atomic<u64> clock{1};
    std::array<PathHandle, 3> directories{};
    std::array<u64, 3> inodes{};

    ResolveContext in(usize directory) const
    {
        return {.start = directories[directory]};
    }

    void perform(Operation& op, usize from, usize to)
    {
        const std::string_view name{&op.name, 1}, new_name{&op.new_name, 1};
        op.from = inodes[from];
        op.to = inodes[to];
        op.start = clock.fetch_add(1);
        // Host allocations of the recording stay outside the operation.
        Result<DirectoryListing> listing{std::in_place};
        switch (op.kind)
        {
            case Kind::create:
            case Kind::mkdir:
            case Kind::symlink:
            {
                const auto type = op.kind == Kind::mkdir     ? NodeType::directory
                                  : op.kind == Kind::symlink ? NodeType::symlink
                                                             : NodeType::regular;
                VirtualFileSystem::OperationGuard operation(vfs);
                CHECK(operation);
                auto made =
                    vfs.create_unlocked(in(from), name, type, 0755, 0, 0, type == NodeType::symlink ? "." : "", false);
                op.code = made.status().code();
                op.result = made ? made.value().node()->metadata().attributes.inode : 0;
                break;
            }
            case Kind::unlink:
            case Kind::rmdir:
                op.code = vfs.remove(in(from), name, op.kind == Kind::rmdir).code();
                break;
            case Kind::rename:
                op.code = vfs.rename(in(from), name, in(to), new_name).code();
                break;
            case Kind::link:
                op.code = vfs.link(in(from), name, in(to), new_name).code();
                break;
            case Kind::lookup:
            case Kind::follow:
            case Kind::nested:
            {
                const char nested[]{op.name, '/', '/', '.', '/', op.new_name};
                const auto path = op.kind == Kind::nested ? std::string_view{nested, sizeof(nested)} : name;
                auto found = vfs.resolve(
                    in(from),
                    path,
                    op.kind == Kind::follow ? FinalComponent::follow : FinalComponent::no_follow
                );
                op.code = found.status().code();
                op.result = found ? found.value().node()->metadata().attributes.inode : 0;
                break;
            }
            case Kind::list:
                listing = directories[from].node->list_from(0);
                op.code = listing.status().code();
                break;
            case Kind::links:
                op.result = directories[from].node->metadata().link_count;
                break;
        }
        op.end = clock.fetch_add(1);
        for (usize index = 0; listing && index < listing.value().count; ++index)
        {
            const auto& entry = listing.value().entries[index];
            op.entries.push_back({entry.name.view().front(), entry.metadata.attributes.inode});
        }
    }

    void clear(PathHandle directory)
    {
        const ResolveContext context{.start = directory};
        for (;;)
        {
            const auto listing = directory.node->list_from(0);
            CHECK(listing);
            if (!listing.value().count)
            {
                return;
            }
            const auto& entry = listing.value().entries[0];
            const bool folder = entry.metadata.type == NodeType::directory;
            if (folder)
            {
                auto inner = vfs.resolve(context, entry.name.view(), FinalComponent::no_follow);
                CHECK(inner);
                clear(inner.value().handle());
            }
            CHECK(vfs.remove(context, entry.name.view(), folder));
        }
    }
};

void random_names_match_a_serial_order(std::string_view base, usize rounds, u64 seed)
{
    constexpr usize operations = 5;
    RandomRun run;
    auto& vfs = run.vfs;
    std::string top{base};
    top += "/r";
    History history;
    Barrier barrier;
    std::vector<std::thread> threads;
    usize overlapping{}, changed{};
    for (usize cpu = 0; cpu < cpus; ++cpu)
    {
        threads.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{static_cast<smp::CpuId>(cpu + 1)};
                disturbance = seed * 1000 + cpu + 1;
                u64 state = seed * 77 + cpu * 7919 + 1;
                const auto random = [&](u64 limit)
                {
                    state = state * 6364136223846793005ull + 1442695040888963407ull;
                    return (state >> 33) % limit;
                };
                for (usize round = 0; round < rounds; ++round)
                {
                    barrier.wait();
                    for (usize index = 0; index < operations; ++index)
                    {
                        auto& op = history[cpu].emplace_back();
                        // Mostly changes, and few names, so that they meet.
                        op.kind = static_cast<Kind>(random(2) ? random(7) : random(12));
                        op.name = static_cast<char>('a' + random(2));
                        op.new_name = static_cast<char>('a' + random(2));
                        run.perform(op, random(3), random(3));
                    }
                    barrier.wait();
                }
            }
        );
    }
    for (usize round = 0; round < rounds; ++round)
    {
        // r/a and r/b are directories, r/a/a a file.
        CHECK(vfs.create(top, NodeType::directory));
        for (const char* path : {"/a", "/b"})
        {
            CHECK(vfs.create(top + path, NodeType::directory));
        }
        const auto file = run.f.make(top + "/a/a");
        std::vector<PathReference> holds;
        for (const char* path : {"", "/a", "/b"})
        {
            auto held = vfs.resolve({}, top + path);
            CHECK(held);
            run.inodes[holds.size()] = held.value().node()->metadata().attributes.inode;
            run.directories[holds.size()] = held.value().handle();
            holds.push_back(std::move(held.value()));
        }
        Search::State start;
        auto& nodes = start.model.nodes;
        for (const auto inode : run.inodes)
        {
            nodes[inode] = {true, 2, 0, {}};
        }
        nodes[file] = {false, 1, 0, {}};
        start.model.add(run.inodes[0], 'a', run.inodes[1]);
        start.model.add(run.inodes[0], 'b', run.inodes[2]);
        start.model.add(run.inodes[1], 'a', file);
        for (auto& operations : history)
        {
            operations.clear();
        }
        barrier.wait();
        barrier.wait();
        for (usize directory = 0; directory < 3; ++directory)
        {
            for (const auto kind : {Kind::list, Kind::links})
            {
                run.perform(history[cpus].emplace_back(Operation{.kind = kind}), directory, directory);
            }
        }
        for (const auto& op : history[0])
        {
            overlapping += std::ranges::any_of(
                history[1],
                [&](const Operation& other) { return op.start < other.end && other.start < op.end; }
            );
            changed += op.code == StatusCode::ok && op.kind < Kind::lookup;
        }
        Search search{.history = history};
        if (!search.run(start))
        {
            std::fprintf(
                stderr,
                "FAIL no serial order: base %s round %zu seed %llu\n",
                top.c_str(),
                round,
                static_cast<unsigned long long>(seed)
            );
            for (const auto& operations : history)
            {
                for (const auto& op : operations)
                {
                    std::fprintf(
                        stderr,
                        " [%llu %llu] kind %u %llu/%c %llu/%c code %u result %llu entries",
                        static_cast<unsigned long long>(op.start),
                        static_cast<unsigned long long>(op.end),
                        static_cast<unsigned>(op.kind),
                        static_cast<unsigned long long>(op.from),
                        op.name ? op.name : '-',
                        static_cast<unsigned long long>(op.to),
                        op.new_name ? op.new_name : '-',
                        static_cast<unsigned>(op.code),
                        static_cast<unsigned long long>(op.result)
                    );
                    for (const auto& entry : op.entries)
                    {
                        std::fprintf(stderr, " %c=%llu", entry.name, static_cast<unsigned long long>(entry.inode));
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            std::_Exit(1);
        }
        run.clear(run.directories[0]);
        CHECK(vfs.rmdir(top));
        for (auto& held : holds)
        {
            CHECK(held.release());
        }
        CHECK(vfs.ram_statistics(false).free_files == run.f.free_nodes);
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    std::printf(
        "random_names base=%s seed=%llu rounds=%zu overlapping=%zu changes=%zu\n",
        top.c_str(),
        static_cast<unsigned long long>(seed),
        rounds,
        overlapping,
        changed
    );
    CHECK(overlapping && changed);
}
} // namespace

// usage: ram-name-races [CASE [ROUNDS [SEED]]]; no case or "all": every one.
int main(int argc, char** argv)
{
    const std::string_view chosen = argc > 1 ? argv[1] : "all";
    const usize rounds = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 4000;
    const u64 seed = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 1;
    const std::pair<std::string_view, void (*)()> cases[]{
        {"created", created_file_is_held},
        {"removal", removal_changes_the_checked_node},
        {"rename", rename_changes_the_checked_nodes},
        {"retries", fifth_attempt_excludes_changes},
        {"provider", mounted_rename_checks_both_entries},
        {"access", parent_access_at_commit},
        {"enumeration", enumeration_and_rename_finish},
        {"parent", nothing_is_created_in_a_removed_directory},
        {"rollback", a_failed_creation_takes_the_lock}
    };
    usize ran = 0;
    for (const auto& [name, test] : cases)
    {
        if (chosen == "all" || chosen == name)
        {
            const smp::ScopedHostedCpu cpu{1};
            test();
            ++ran;
        }
    }
    if (chosen == "all" || chosen == "random")
    {
        random_names_match_a_serial_order("/tmp", rounds, seed);
        random_names_match_a_serial_order("/dev/shm", rounds, seed + 1);
        ++ran;
    }
    CHECK(ran);
    std::printf("OK_RAM_NAME_RACES scope=model case=%.*s guest=0 hardware_smp=0\n", int(chosen.size()), chosen.data());
}
