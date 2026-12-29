#include <ok/fs/ext4/mount.hpp>
#include "../../src/fs/inotify.hpp"
#include "ext4_owned_support.hpp"
#include "ext4_realtime_model.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

using namespace ok;
using namespace ok::fs;
using namespace owned_fixture;

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL mounted rename:%d: %s\n", __LINE__, #x);                                        \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
Bytes dirty_empty(Bytes image)
{
    w32(image, 1120, r32(image, 1120) | 4U);
    super_crc(image);
    return image;
}

// The last VFS attempt holds the name gate; a direct name change must wait
// for it before it is admitted.
template <typename Operation>
void excluded(Ext4MountedMetadata<1>& mount, Operation operation)
{
    CHECK(name_gate.enter_exclusive());
    const auto epoch = mount.report().epoch;
    std::atomic<bool> done{};
    std::thread other(
        [&]
        {
            const smp::ScopedHostedCpu cpu(1);
            CHECK(operation());
            done = true;
        }
    );
    while (!(smp::cpu_mode(1) & smp::cpu_mode_spinning) && !done)
    {
        std::this_thread::yield();
    }
    CHECK(!done && mount.report().epoch == epoch && mount.report().phase == Ext4MountPhase::readable);
    name_gate.leave_exclusive();
    other.join();
}
} // namespace

static void creation_witnesses(std::string_view leaf)
{
    Ext4CreateUpdate create{};
    create.name = leaf;
    Ext4CreatePlan images{};
    images.after[0].fill(1);
    Ext4CreateBlock record{};
    decltype(images.before) before_images{};
    images.count = 5;
    create.attributes.type = NodeType::regular;
    CHECK(Ext4CreateWitnessCodec::encode(create, images, record));
    Ext4CreateWitness regular{};
    CHECK(
        Ext4CreateWitnessCodec::decode(
            record,
            std::span{images.after}.first(5),
            std::span{before_images}.first(5),
            regular
        )
    );
    CHECK(regular.update.name == leaf && before_images == images.before);
    images.count = 7;
    images.targets[5] = 1234;
    create.attributes.type = NodeType::directory;
    CHECK(Ext4DirectoryCreateWitnessCodec::encode(create, images, record));
    Ext4DirectoryCreateWitness directory{};
    CHECK(
        Ext4DirectoryCreateWitnessCodec::decode(
            record,
            std::span{images.after}.first(7),
            std::span{before_images}.first(7),
            directory
        )
    );
    CHECK(directory.update.name == leaf && directory.physical == 1234 && before_images == images.before);
}

int main(int argc, char** argv)
{
    CHECK(argc == 3);
    std::ifstream input(argv[1], std::ios::binary);
    CHECK(input);
    const Bytes original((std::istreambuf_iterator<char>(input)), {});
    CHECK(original.size() == 32 * 1024 * 1024);
    Disk disk(dirty_empty(original));
    Ext4MountedMetadata<1>::Registry registry;
    auto key = registry.register_device(disk, 17);
    CHECK(key);
    auto mount = std::make_unique<Ext4MountedMetadata<1>>(Ext4MountedPolicy::ordered_data_dirty_noatime);
    CHECK(mount->mount(registry, key.value(), {0, disk.live.size() / 512}));
    auto* root = mount->root();
    CHECK(root);
    auto vfs = std::make_unique<VirtualFileSystem>();
    CHECK(vfs->create("/mnt", NodeType::directory));
    CHECK(vfs->mount("/mnt", *root));
    auto* retained = vfs->lookup("/mnt/seed");
    CHECK(retained && retained->retain());
    const auto before = retained->query_metadata();
    CHECK(before);
    CHECK(before.value().attributes.inode == 12);
    testing::ext4_clock::reset();
    const usize original_writes = disk.writes, original_flushes = disk.flushes;
    const Bytes same_name_before = disk.live;
    CHECK(root->lookup_child_retained(std::string(255, 'x')).status().code() == StatusCode::not_found);
    for (usize length : {256, 257})
    {
        const std::string name(length, 'x');
        CHECK(root->lookup_child(name).status().code() == StatusCode::name_too_long);
        CHECK(root->lookup_child_retained(name).status().code() == StatusCode::name_too_long);
        CHECK(
            root->create_child_retained(name, {NodeType::regular, 0644, 0, 0}).status().code()
            == StatusCode::name_too_long
        );
        CHECK(root->remove(name, false).code() == StatusCode::name_too_long);
        CHECK(root->rename("seed", *root, name).code() == StatusCode::name_too_long);
        CHECK(
            root->rename_checked(name, *root, "note", {*retained, nullptr, {}, {}}).status().code()
            == StatusCode::name_too_long
        );
    }
    const ResolveContext user{.credentials = {1000, 1000}, .check_search = true};
    auto directory = root->lookup_child_retained("lost+found");
    CHECK(directory);
    auto stale_move = root->rename_checked("seed", *directory.value(), "note", {*root, nullptr, {}, {}});
    CHECK(stale_move && !stale_move.value());
    CHECK(
        root->rename_checked("seed", *directory.value(), "note", {*retained, nullptr, {}, user}).status().code()
        == StatusCode::denied
    );
    CHECK(directory.value()->release());
    auto stale_source = root->rename_checked("seed", *root, "note", {*root, nullptr, {}, {}});
    CHECK(stale_source && !stale_source.value());
    auto stale_target = root->rename_checked("seed", *root, "seed", {*retained, nullptr, {}, {}});
    CHECK(stale_target && !stale_target.value());
    CHECK(
        root->rename_checked("seed", *root, "note", {*retained, nullptr, user, {}}).status().code()
        == StatusCode::denied
    );
    CHECK(vfs->rename("/mnt/seed", "/mnt/seed"));
    CHECK(vfs->rename("/mnt/missing", "/mnt/missing").code() == StatusCode::not_found);
    CHECK(disk.live == same_name_before && disk.durable == same_name_before);
    CHECK(disk.writes == original_writes && disk.flushes == original_flushes);
    CHECK(mount->report().phase == Ext4MountPhase::readable && mount->report().epoch == 1);
    CHECK(vfs->rename("/mnt/seed", "/mnt/note").code() == StatusCode::io_error);
    CHECK(disk.writes == original_writes && disk.flushes == original_flushes);
    CHECK(mount->report().phase == Ext4MountPhase::readable && mount->report().epoch == 1);
    CHECK(root->rename("seed", *retained, "note").code() == StatusCode::unsupported);
    testing::ext4_clock::set({{1700000111, 123456789}, {0, 1}, 1, time::RealtimeOrigin::administrator_software});
    CHECK(vfs->rename("/mnt/seed", "/mnt/note"));
    CHECK(!vfs->lookup("/mnt/seed"));
    CHECK(vfs->lookup("/mnt/note") == retained);
    CHECK(retained->name() == "note");
    const auto after = retained->query_metadata();
    CHECK(after);
    CHECK(after.value().attributes.inode == before.value().attributes.inode);
    CHECK(after.value().attributes.change.seconds == 1700000111);
    CHECK(after.value().attributes.change.nanoseconds == 123456789);
    CHECK(mount->report().epoch == 2 && mount->report().phase == Ext4MountPhase::readable);
    const usize writes = disk.writes, flushes = disk.flushes;
    const Bytes no_op_before = disk.live;
    testing::ext4_clock::reset();
    CHECK(vfs->rename("/mnt/note", "/mnt/note"));
    CHECK(disk.live == no_op_before && disk.durable == no_op_before);
    const auto unchanged = retained->query_metadata();
    CHECK(unchanged);
    CHECK(unchanged.value().attributes.change.seconds == after.value().attributes.change.seconds);
    CHECK(unchanged.value().attributes.change.nanoseconds == after.value().attributes.change.nanoseconds);
    CHECK(unchanged.value().attributes.modification.seconds == after.value().attributes.modification.seconds);
    CHECK(unchanged.value().attributes.modification.nanoseconds == after.value().attributes.modification.nanoseconds);
    CHECK(retained->name() == "note" && mount->report().epoch == 2);
    CHECK(disk.writes == writes && disk.flushes == flushes);
    CHECK(mount->report().phase == Ext4MountPhase::readable);
    testing::ext4_clock::set({{1700000111, 123456789}, {0, 1}, 1, time::RealtimeOrigin::administrator_software});
    CHECK(vfs->rename("/mnt/note", "/mnt/text"));
    CHECK(vfs->lookup("/mnt/text") == retained && retained->name() == "text");
    CHECK(!vfs->lookup("/mnt/note"));
    CHECK(mount->report().epoch == 3);
    CHECK(retained->release());
    CHECK(disk.live == disk.durable);
    Disk restarted(disk.durable);
    Ext4MountedMetadata<1>::Registry next_registry;
    auto next_key = next_registry.register_device(restarted, 19);
    CHECK(next_key);
    auto reclaim = std::make_unique<Ext4MountedReclaimWorkspace>();
    auto next_mount =
        std::make_unique<Ext4MountedMetadata<1>>(Ext4MountedPolicy::ordered_data_dirty_noatime, reclaim.get());
    CHECK(next_mount->mount(next_registry, next_key.value(), {0, restarted.live.size() / 512}));
    auto* next_root = next_mount->root();
    CHECK(next_root);
    CHECK(next_root->lookup_child("text"));
    CHECK(next_root->lookup_child("seed").status().code() == StatusCode::not_found);
    const auto prior_writes = restarted.writes;
    CHECK(
        next_root->create_child_checked("denied", {NodeType::regular, 0644, 1000, 1000}, user).status().code()
        == StatusCode::denied
    );
    CHECK(next_root->remove_checked("text", false, user).code() == StatusCode::denied);
    CHECK(restarted.writes == prior_writes && next_mount->report().phase == Ext4MountPhase::readable);
    auto sticky = next_root->create_child_retained("sticky", {NodeType::directory, 01777, 0, 0});
    CHECK(sticky);
    auto victim = sticky.value()->create_child_retained("victim", {NodeType::regular, 0644, 2000, 2000});
    CHECK(victim);
    const auto before_remove = restarted.writes;
    CHECK(sticky.value()->remove_checked("victim", false, user).code() == StatusCode::permission);
    CHECK(restarted.writes == before_remove && victim.value()->metadata().link_count == 1);
    CHECK(victim.value()->release() && sticky.value()->release());
    CHECK(vfs->create("/mnt/sub", NodeType::directory));
    CHECK(vfs->create("/mnt/sub/existing", NodeType::regular));
    CHECK(vfs->rename("/mnt/text", "/mnt/sub/existing").code() == StatusCode::already_exists);
    CHECK(vfs->lookup("/mnt/text") == retained && vfs->lookup("/mnt/sub/existing") != retained);

    // A name that is gone at the commit asks for another walk, before any write.
    CHECK(vfs->create("/next", NodeType::directory) && vfs->mount("/next", *next_root));
    CHECK(vfs->create("/next/sub", NodeType::directory) && vfs->create("/next/sub/existing", NodeType::regular));
    auto held_text = vfs->resolve({}, "/next/text");
    auto held_sub = vfs->resolve({}, "/next/sub");
    auto held_existing = vfs->resolve({}, "/next/sub/existing");
    CHECK(held_text && held_sub && held_existing);
    auto* text = held_text.value().node();
    auto* sub = held_sub.value().node();
    auto* existing = held_existing.value().node();
    namespace n = fs::notify;
    const auto watch = n::create(nullptr, {}, 0, false).value();
    auto mark = [&](Node& node, u32 mask)
    { return n::add(watch, n::identify(node, node.metadata()), vfs.get(), 2, mask, n::detach_sequence).value(); };
    constexpr u32 names = n::created | n::deleted | n::moved_from | n::moved_to;
    const auto from = mark(*next_root, names), to = mark(*sub, names);
    const auto stale_writes = restarted.writes;
    RemovalCheck wrong_file{*existing};
    CHECK(next_root->remove_checked("text", false, {}, &wrong_file) && wrong_file.changed);
    CHECK(restarted.writes == stale_writes && next_mount->report().phase == Ext4MountPhase::readable);
    const auto conflict = [&](std::string_view from, Node& destination, std::string_view to, const RenameCheck& check)
    {
        const auto renamed = next_root->rename_checked(from, destination, to, check);
        CHECK(renamed && !renamed.value());
        CHECK(restarted.writes == stale_writes && next_mount->report().phase == Ext4MountPhase::readable);
    };
    conflict("gone", *next_root, "new", {*text, nullptr, {}, {}});
    conflict("gone", *next_root, "text", {*existing, text, {}, {}});
    conflict("text", *next_root, "gone", {*text, existing, {}, {}});
    conflict("gone", *sub, "new", {*text, nullptr, {}, {}});
    conflict("text", *sub, "gone", {*text, existing, {}, {}});

    // The open that creates a file is listed together with the entry.
    n::Alias opener{.parent = n::identify(*next_root, next_root->metadata()), .slot = 4};
    CHECK(opener.name.assign("direct"));
    excluded(
        *next_mount,
        [&]
        {
            auto made = next_root->create_child_checked("direct", {NodeType::regular, 0644, 0, 0}, {.alias = &opener});
            return made ? made.value()->release() : made.status();
        }
    );
    auto direct = next_root->lookup_child_retained("direct");
    CHECK(direct && n::tracked(opener) && opener.self == n::identify(*direct.value(), direct.value()->metadata()));
    const auto self = mark(*direct.value(), n::delete_self);
    CHECK(direct.value()->release());
    excluded(*next_mount, [&] { return next_root->rename("text", *next_root, "renamed"); });
    excluded(*next_mount, [&] { return next_root->rename("renamed", *sub, "moved"); });
    CHECK(!opener.unlinked);
    excluded(*next_mount, [&] { return next_root->remove("direct", false); });
    CHECK(opener.unlinked);
    n::withdraw(opener);
    auto event = [&](i32 wd, u32 mask, std::string_view name = {})
    {
        n::Event expected{wd, mask, 0, name};
        u32 cookie = 0;
        auto count = n::read(
            watch,
            expected.size(),
            [](u64) { return Status::success(); },
            [&](const std::byte* data, usize size)
            {
                for (usize i = 0; i < 4; ++i)
                {
                    cookie |= std::to_integer<u32>(data[8 + i]) << (i * 8);
                }
                expected.cookie = cookie;
                std::array<std::byte, 272> wire;
                expected.encode(wire, false);
                return size == expected.size() && !__builtin_memcmp(data, wire.data(), size);
            }
        );
        CHECK(count && count.value() == expected.size());
        return cookie;
    };
    event(from, n::created, "direct");
    auto cookie = event(from, n::moved_from, "text");
    CHECK(cookie && cookie == event(from, n::moved_to, "renamed"));
    cookie = event(from, n::moved_from, "renamed");
    CHECK(cookie && cookie == event(to, n::moved_to, "moved"));
    event(from, n::deleted, "direct");
    event(self, n::delete_self);
    event(self, n::ignored);
    CHECK(!n::available(watch));
    n::release(watch);
    CHECK(!vfs->lookup("/next/direct") && !vfs->lookup("/next/text") && !vfs->lookup("/next/renamed"));
    CHECK(vfs->lookup("/next/sub/moved") == text && vfs->lookup("/next/sub/existing") == existing);
    CHECK(held_text.value().release() && held_sub.value().release() && held_existing.value().release());
    const std::string parent = "/next/" + std::string(255, 'p');
    const std::string leaf(255, 'f'), renamed(255, 'g');
    creation_witnesses(leaf);
    auto require_change = [](Status status)
    {
        if (!status)
        {
            std::fprintf(stderr, "%.*s\n", int(status.message().size()), status.message().data());
        }
        CHECK(status);
    };
    require_change(vfs->create(parent, NodeType::directory));
    require_change(vfs->create(parent + "/" + leaf, NodeType::regular));
    require_change(vfs->unlink(parent + "/" + leaf));
    require_change(vfs->rename("/next/sub/moved", parent + "/" + leaf));
    require_change(vfs->rename(parent + "/" + leaf, parent + "/" + renamed));
    require_change(vfs->rename(parent + "/" + renamed, "/next/sub/" + leaf));
    CHECK(vfs->lookup("/next/sub/" + leaf));
    save(argv[2], restarted.durable);
    std::puts("PASS mounted VFS rename: two journalled mutations, retained inode, namespace renewal and restart");
}
