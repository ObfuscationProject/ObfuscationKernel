// Hosted fallible VFS boundary tests; no guest CPU or device transport.
#include "../../src/fs/path_metrics.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>
using namespace ok;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

class CheckedNode final : public fs::Node
{
public:
    fs::NodeType type{fs::NodeType::regular};
    CheckedNode* child{};
    fs::VirtualFileSystem* vfs{};
    mutable usize queries{}, reads{}, listings{}, callback_checks{};
    usize pins{}, retains{}, releases{}, writes{}, mutations{}, lookups{};
    usize fail_query{}, fail_lookup{}, fail_release{};
    std::string_view fail_lookup_name{};
    std::string_view mutation_success{}, cleanup_success{};
    bool fail_write{}, fail_mutation{}, fail_read{}, fail_list{}, reenter{};
    usize last_write_offset{};

    std::string_view name() const override
    {
        return "checked";
    }

    fs::Metadata metadata() const override
    {
        return {.type = type, .size = 6, .mode = fs::mode_for(type, 0777)};
    }

    Result<fs::Metadata> query_metadata() const override
    {
        if (++queries == fail_query)
        {
            return Status::io_error("metadata read failed");
        }
        return metadata();
    }

    fs::Node* lookup(std::string_view name) override
    {
        return name == "file" ? child : name == ".." ? this : nullptr;
    }

    Result<fs::Node*> lookup_child(std::string_view name) override
    {
        ++lookups;
        if (lookups == fail_lookup || (!fail_lookup_name.empty() && name == fail_lookup_name))
        {
            return Status::io_error("directory read failed");
        }
        auto* node = lookup(name);
        return node ? Result<fs::Node*>{node} : Result<fs::Node*>{Status::not_found()};
    }

    Status retain() override
    {
        ++retains;
        ++pins;
        return Status::success();
    }

    void check_callback() const
    {
        if (!reenter)
        {
            return;
        }
        CHECK(vfs);
        auto stat = vfs->stat("/file");
        auto listing = vfs->list("/");
        CHECK(!stat && stat.status().code() == StatusCode::busy);
        CHECK(!listing && listing.status().code() == StatusCode::busy);
        CHECK(vfs->write_file("/file", {}).code() == StatusCode::busy);
        ++callback_checks;
    }

    Status release() override
    {
        check_callback();
        CHECK(pins);
        --pins;
        return ++releases == fail_release ? Status::io_error("cleanup failed")
                                          : Status{StatusCode::ok, cleanup_success};
    }

    Result<fs::FileBuffer> read(usize, usize count) const override
    {
        check_callback();
        ++reads;
        if (fail_read)
        {
            return Status::io_error("file read failed");
        }
        fs::FileBuffer out{};
        out.size = count < 6 ? count : 6;
        for (usize i = 0; i < out.size; ++i)
        {
            out.data[i] = static_cast<std::byte>("abcdef"[i]);
        }
        return out;
    }

    Status write(usize offset, std::span<const std::byte>) override
    {
        ++writes;
        last_write_offset = offset;
        return fail_write ? Status::no_space("write failed") : Status::success();
    }

    Status change()
    {
        ++mutations;
        return fail_mutation ? Status::denied("mutation failed") : Status{StatusCode::ok, mutation_success};
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return change();
    }

    Status create_symlink(std::string_view name, std::string_view target, u32, u32) override
    {
        CHECK(name == "link" && target == "file");
        return change();
    }

    Status remove(std::string_view, bool) override
    {
        return change();
    }

    Status rename(std::string_view, fs::Node&, std::string_view) override
    {
        return change();
    }

    Status link(std::string_view, fs::Node&) override
    {
        return change();
    }

    Status chmod(u32) override
    {
        return change();
    }

    Status chown(u32, u32) override
    {
        return change();
    }

    Result<fs::DirectoryListing> list(fs::DirectoryReadIntent = fs::DirectoryReadIntent::access) const override
    {
        check_callback();
        ++listings;
        if (fail_list)
        {
            return Status::io_error("listing read failed");
        }
        Result<fs::DirectoryListing> result{std::in_place};
        if (child)
        {
            result.value().count = 1;
            CHECK(result.value().entries[0].name.assign("file"));
            result.value().entries[0].metadata = child->metadata();
        }
        return result;
    }
};

struct Fixture
{
    CheckedNode root, file;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService service;
    u32 pid{};

    Fixture()
    {
        root.type = fs::NodeType::directory;
        root.child = &file;
        CHECK(vfs.mount("/", root));
        CHECK(console.start());
        CHECK(service.initialize(vfs, console, scheduler));
        auto process = scheduler.create_user_process(
            "checked-vfs",
            arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
        );
        CHECK(process);
        pid = process.value();
        CHECK(service.activate(pid));
        root.vfs = file.vfs = &vfs;
        root.queries = root.lookups = 0;
    }

    sched::OpenFileDescription* description(posix::Fd fd)
    {
        auto* slot = scheduler.find(pid)->resources().files.entry(fd);
        return slot && slot->used ? scheduler.open_description(slot->description) : nullptr;
    }

    ~Fixture()
    {
        root.reenter = file.reenter = false;
        for (posix::Fd fd = 3; fd < static_cast<posix::Fd>(posix::max_open_files); ++fd)
        {
            if (description(fd))
            {
                static_cast<void>(service.close(fd));
            }
        }
        auto& resources = scheduler.find(pid)->resources();
        if (resources.cwd_node)
        {
            static_cast<void>(resources.cwd_node->release());
            resources.cwd_node = nullptr;
        }
        CHECK(file.pins == 0 && root.pins == 0);
    }
};

void descriptors()
{
    auto f = std::make_unique<Fixture>();
    auto opened = f->service.open("/file", posix::o_RDWR | posix::o_APPEND);
    CHECK(opened);
    auto fd = opened.value();
    auto* description = f->description(fd);
    CHECK(description);
    description->offset = 2;
    std::array<std::byte, 1> bytes{};
    f->file.fail_query = f->file.queries + 1;
    auto write = f->service.write(fd, bytes);
    CHECK(!write && write.status().code() == StatusCode::io_error);
    CHECK(description->offset == 2 && f->file.writes == 0);
    f->file.fail_query = 0;
    f->file.fail_write = true;
    write = f->service.write(fd, bytes);
    CHECK(!write && write.status().code() == StatusCode::no_space);
    CHECK(description->offset == 2 && f->file.last_write_offset == 6);
    f->file.fail_write = false;
    CHECK(f->service.write(fd, bytes));
    CHECK(description->offset == 7);
    f->file.fail_query = f->file.queries + 1;
    auto seek = f->service.seek(fd, 0, posix::SeekWhence::end);
    CHECK(!seek && seek.status().code() == StatusCode::io_error);
    CHECK(description->offset == 7);
    f->file.fail_query = f->file.queries + 1;
    CHECK(f->service.seek(fd, 2, posix::SeekWhence::set));
    CHECK(f->service.seek(fd, 1, posix::SeekWhence::current));
    CHECK(f->file.queries + 1 == f->file.fail_query && description->offset == 3);
    auto stat = f->service.fstat(fd);
    CHECK(!stat && stat.status().code() == StatusCode::io_error);
    f->file.fail_query = f->file.queries + 1;
    auto ready = f->service.ready_events(fd, posix::ReadyEvents::readable);
    CHECK(!ready && ready.status().code() == StatusCode::io_error);
}

void path_cleanup()
{
    for (int operation = 0; operation < 4; ++operation)
    {
        auto f = std::make_unique<Fixture>();
        if (operation == 3)
        {
            f->file.type = fs::NodeType::symlink;
        }
        f->file.fail_release = 1;
        std::array<std::byte, 8> bytes{};
        Status result;
        if (operation == 0)
        {
            result = f->service.stat("/file").status();
        }
        if (operation == 1)
        {
            result = f->service.chmod("/file", 0600);
        }
        if (operation == 2)
        {
            result = f->service.chown("/file", 0, 0);
        }
        if (operation == 3)
        {
            result = f->service.readlinkat(posix::at_FDCWD, "/file", bytes).status();
        }
        CHECK(!result && result.message() == "cleanup failed" && f->file.pins == 0 && f->file.releases == 1);
    }
    auto f = std::make_unique<Fixture>();
    f->file.fail_query = 2;
    f->file.fail_release = 1;
    auto stat = f->service.stat("/file");
    CHECK(!stat && stat.status().message() == "metadata read failed");
    CHECK(f->file.releases == 1 && f->file.pins == 0);
    f->file.fail_query = 0;
    f->file.fail_mutation = true;
    f->file.fail_release = 2;
    auto status = f->service.chmod("/file", 0600);
    CHECK(!status && status.message() == "mutation failed");
    CHECK(f->file.releases == 2 && f->file.pins == 0);
}

void directory_descriptors()
{
    auto f = std::make_unique<Fixture>();
    f->file.type = fs::NodeType::directory;
    auto opened = f->service.open("/file", posix::o_RDONLY);
    CHECK(opened);
    auto fd = opened.value();
    for (int operation = 0; operation < 3; ++operation)
    {
        f->file.fail_query = f->file.queries + 1;
        std::array<std::byte, 64> bytes{};
        Status result;
        if (operation == 0)
        {
            result = f->service.getdents64(fd, bytes).status();
        }
        if (operation == 1)
        {
            result = f->service.fchdir(fd);
        }
        if (operation == 2)
        {
            result = f->service.openat(fd, "missing", posix::o_RDONLY).status();
        }
        CHECK(!result && result.code() == StatusCode::io_error && f->description(fd)->offset == 0);
    }
    f->file.fail_query = 0;
    f->file.fail_release = f->file.releases + 1;
    auto cwd = f->scheduler.find(f->pid)->resources().cwd_node;
    auto status = f->service.chdir("/file");
    CHECK(!status && status.message() == "cleanup failed");
    CHECK(f->scheduler.find(f->pid)->resources().cwd_node == cwd && f->file.pins == 1);
    f->file.fail_release = 0;
    CHECK(f->service.fchdir(fd));
    CHECK(f->file.pins == 2);
}

void symlink_publication()
{
    auto f = std::make_unique<Fixture>();
    // The provider has committed, but the name is already gone or unreadable.
    for (usize fail : {0u, 2u})
    {
        f->root.lookups = f->root.mutations = 0;
        f->root.fail_lookup = fail;
        CHECK(f->service.symlinkat("file", posix::at_FDCWD, "/link"));
        CHECK(f->root.mutations == 1 && f->root.lookups == 1);
    }
    f->root.fail_lookup = 0;
    f->root.fail_mutation = true;
    CHECK(f->service.symlinkat("file", posix::at_FDCWD, "/link").code() == StatusCode::denied);
}

void namespace_errors()
{
    for (int operation = 0; operation < 6; ++operation)
    {
        auto f = std::make_unique<Fixture>();
        f->root.fail_lookup_name = "file";
        Status result;
        if (operation == 0)
        {
            result = f->vfs.stat("/file").status();
        }
        if (operation == 1)
        {
            result = f->vfs.read_file("/file").status();
        }
        if (operation == 2)
        {
            result = f->vfs.chmod("/file", 0600);
        }
        if (operation == 3)
        {
            result = f->vfs.chown("/file", 0, 0);
        }
        if (operation == 4)
        {
            result = f->vfs.unlink("/file");
        }
        if (operation == 5)
        {
            result = f->vfs.rename("/file", "/missing");
        }
        CHECK(
            !result && result.message() == "directory read failed" && f->root.mutations == 0 && f->file.mutations == 0
        );
    }
    auto f = std::make_unique<Fixture>();
    f->root.fail_lookup_name = "missing";
    auto created = f->vfs.create("/missing", fs::NodeType::regular);
    CHECK(!created && created.message() == "directory read failed" && f->root.mutations == 0);
    auto renamed = f->vfs.rename("/file", "/missing");
    CHECK(!renamed && renamed.message() == "directory read failed" && f->root.mutations == 0);
    auto linked = f->vfs.link("/file", "/missing");
    CHECK(!linked && linked.message() == "directory read failed" && f->root.mutations == 0);
    f->root.fail_lookup_name = {};
    // A provider with only name-based operations cannot verify the entries.
    CHECK(f->vfs.unlink("/file").code() == StatusCode::unsupported && f->root.mutations == 0);
    renamed = f->vfs.rename("/file", "/missing");
    CHECK(renamed.code() == StatusCode::unsupported && f->root.mutations == 0);
    CHECK(syscall::ErrnoMapper::errno_for(renamed) == syscall::linux_ENOSYS);
    linked = f->vfs.link("/file", "/file");
    CHECK(!linked && linked.code() == StatusCode::already_exists && f->root.mutations == 0);
    linked = f->vfs.link("/file", "/missing");
    CHECK(linked && f->root.mutations == 1);
}

void retained_payload_cleanup()
{
    // The acquired path hold is consumed once, including an erroring release.
    for (int kind = 0; kind < 4; ++kind)
    {
        for (bool primary : {false, true})
        {
            for (bool cleanup : {false, true})
            {
                auto f = std::make_unique<Fixture>();
                auto& node = kind == 0 ? f->root : f->file;
                const auto pins = node.pins, retains = node.retains, releases = node.releases;
                node.reenter = true;
                if (kind == 3)
                {
                    node.mutation_success = "mutation succeeded";
                    node.cleanup_success = "cleanup succeeded";
                }
                if (cleanup)
                {
                    node.fail_release = releases + 1;
                }
                if (primary)
                {
                    if (kind == 0)
                    {
                        node.fail_list = true;
                    }
                    if (kind == 1)
                    {
                        node.fail_read = true;
                    }
                    if (kind == 2)
                    {
                        node.fail_query = node.queries + 2; // Resolver query precedes stat query.
                    }
                    if (kind == 3)
                    {
                        node.fail_mutation = true;
                    }
                }
                Status observed;
                if (kind == 0)
                {
                    auto result = f->vfs.list("/");
                    observed = result.status();
                    if (result)
                    {
                        CHECK(
                            result.value().count == 1 && result.value().entries[0].name.view() == "file"
                            && result.value().entries[0].metadata.type == fs::NodeType::regular
                            && result.value().entries[0].metadata.size == 6
                        );
                    }
                    CHECK(node.listings == 1 && node.callback_checks == 2);
                }
                if (kind == 1)
                {
                    auto result = f->vfs.read_file("/file");
                    observed = result.status();
                    if (result)
                    {
                        CHECK(result.value().size == 6);
                        for (usize i = 0; i < 6; ++i)
                        {
                            CHECK(result.value().data[i] == static_cast<std::byte>("abcdef"[i]));
                        }
                    }
                    CHECK(node.reads == 1 && node.callback_checks == 2);
                }
                if (kind == 2)
                {
                    auto result = f->vfs.stat("/file");
                    observed = result.status();
                    if (result)
                    {
                        CHECK(result.value().size == 6 && result.value().type == fs::NodeType::regular);
                    }
                }
                if (kind == 3)
                {
                    observed = f->vfs.chmod("/file", 0600);
                }
                if (primary)
                {
                    constexpr std::string_view
                        errors[]{"listing read failed", "file read failed", "metadata read failed", "mutation failed"};
                    CHECK(!observed && observed.message() == errors[kind]);
                }
                else if (cleanup)
                {
                    CHECK(!observed && observed.message() == "cleanup failed");
                }
                else
                {
                    CHECK(observed);
                    if (kind == 3)
                    {
                        CHECK(observed.message() == "cleanup succeeded");
                    }
                }
                CHECK(node.retains == retains + 1 && node.releases == releases + 1 && node.pins == pins);
                CHECK(node.callback_checks >= 1);
                node.fail_list = node.fail_read = node.fail_mutation = false;
                node.fail_query = node.fail_release = 0;
                CHECK(f->vfs.stat("/file")); // Both failure paths release operation admission.
            }
        }
    }
    {
        auto f = std::make_unique<Fixture>();
        f->file.fail_query = f->file.queries + 2;
        f->file.fail_release = f->file.releases + 1;
        auto result = f->vfs.read_file("/file");
        CHECK(!result && result.status().message() == "metadata read failed");
        CHECK(f->file.reads == 0 && f->file.retains == 1 && f->file.releases == 1 && !f->file.pins);
        f->file.fail_query = f->file.fail_release = 0;
        auto first = f->vfs.read_file("/file");
        auto second = f->vfs.read_file("/file");
        CHECK(first && second && first.value().size == 6 && second.value().size == 6);
        first.value().data[0] = std::byte{'z'};
        first.value().size = 1;
        CHECK(second.value().data[0] == std::byte{'a'} && second.value().size == 6);
    }
}

void ram_listing_storage()
{
    constexpr usize count = 3 * fs::directory_listing_capacity + 5; // More than an index holds.
    static_assert(count > fs::indexed_child_nodes);
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    auto root = std::make_unique<fs::RamNode>();
    auto children = std::make_unique<std::array<fs::RamNode, count>>();
    CHECK(root->configure("/", fs::NodeType::directory, nullptr));
    CHECK(vfs->mount("/", *root));
    auto empty_direct = root->list();
    auto empty_vfs = vfs->list("/");
    CHECK(empty_direct && empty_vfs && !empty_direct.value().count && !empty_vfs.value().count);
    empty_direct.value().count = 1;
    CHECK(empty_vfs.value().count == 0);
    const std::array<std::byte, 4> data{std::byte{'t'}, std::byte{'e'}, std::byte{'s'}, std::byte{'t'}};
    for (usize i = 0; i < children->size(); ++i)
    {
        char name[16];
        CHECK(std::snprintf(name, sizeof(name), "entry-%02zu", i) > 0);
        CHECK((*children)[i].configure_readonly(name, std::span(data).first(i % 5), 0600 | (i % 8)));
        CHECK((*children)[i].chown(1000 + i, 2000 + i));
        CHECK(root->attach_child((*children)[i]));
    }
    // The children exceed one 32-entry page: list() refuses, the VFS returns
    // the first page, and list_from pages through all of them in order.
    auto full_direct = root->list();
    CHECK(!full_direct && full_direct.status().code() == StatusCode::overflow);
    auto first_vfs = vfs->list("/");
    CHECK(first_vfs && first_vfs.value().count == fs::directory_listing_capacity);
    std::vector<fs::DirectoryEntry> paged;
    for (usize start = 0;;)
    {
        auto page = root->list_from(start);
        CHECK(page);
        for (usize i = 0; i < page.value().count; ++i)
        {
            paged.push_back(page.value().entries[i]);
        }
        start += page.value().count;
        if (page.value().count < page.value().entries.size())
        {
            break;
        }
    }
    CHECK(paged.size() == count);
    for (usize i = 0; i < count; ++i)
    {
        char name[16];
        CHECK(std::snprintf(name, sizeof(name), "entry-%02zu", i) > 0);
        std::vector<const fs::DirectoryEntry*> views{&paged[i]};
        if (i < fs::directory_listing_capacity)
        {
            views.push_back(&first_vfs.value().entries[i]);
        }
        for (const auto* entry : views)
        {
            CHECK(entry->name.view() == name && entry->metadata.type == fs::NodeType::regular);
            CHECK(
                entry->metadata.size == i % 5
                && entry->metadata.mode == fs::mode_for(fs::NodeType::regular, 0600 | (i % 8))
            );
            CHECK(
                entry->metadata.uid == 1000 + i && entry->metadata.gid == 2000 + i && entry->metadata.link_count == 1
            );
            CHECK(entry->metadata.block_size == fs::metadata_block_size && entry->metadata.blocks == (i % 5 ? 1u : 0u));
        }
    }
    CHECK(paged[0].name.assign("changed"));
    paged[0].metadata.uid = 99;
    CHECK(first_vfs.value().entries[0].name.view() == "entry-00" && first_vfs.value().entries[0].metadata.uid == 1000);
    CHECK(empty_vfs.value().count == 0);
    auto invalid = (*children)[0].list();
    CHECK(!invalid && invalid.status().code() == StatusCode::invalid_argument);
}

// A directory whose names change in its own callbacks, where another CPU could
// change them between two steps of an open.
struct ChangingNode final : fs::Node
{
    fs::NodeType type{fs::NodeType::directory};
    ChangingNode* child{};
    ChangingNode* next_child{}; // Takes the name as the next lookup returns.
    bool present{true};
    void (*after_lookup)(){};
    usize vanish{}, creations{};
    std::optional<u16> device{};
    mutable usize withdrawals_left{};
    bool identify_withdrawn{};
    void (*on_withdrawn)(){};
    mutable usize queries_left{};
    void (*after_queries)(){};

    std::string_view name() const override
    {
        return "changing";
    }

    fs::Metadata metadata() const override
    {
        return {.type = type, .mode = fs::mode_for(type, 0777), .link_count = 1};
    }

    Result<fs::Metadata> query_metadata() const override
    {
        const auto result = metadata();
        if (queries_left && --queries_left == 0)
        {
            after_queries();
        }
        return result;
    }

    fs::ModuleDevice module_device() const override
    {
        if (!device)
        {
            return {};
        }
        const auto view = fs::kernel_module_files.node(*device);
        if (!view.used && withdrawals_left && --withdrawals_left == 0)
        {
            on_withdrawn();
        }
        if (!view.used && !identify_withdrawn)
        {
            return {};
        }
        return {view.major, view.minor, *device, view.generation};
    }

    fs::Node* lookup(std::string_view name) override
    {
        if (name != "name" || !present)
        {
            return nullptr;
        }
        if (after_lookup)
        {
            present = false;
            after_lookup();
        }
        auto* found = child;
        if (next_child)
        {
            child = std::exchange(next_child, nullptr);
        }
        return found;
    }

    // The name appears before each creation, and is gone before the next lookup
    // until `vanish` runs out.
    Result<fs::Node*> create_child(std::string_view, const fs::InitialNodeAttributes&) override
    {
        ++creations;
        present = vanish == 0;
        vanish -= vanish != 0;
        return Status::already_exists("created meanwhile");
    }

    Result<fs::FileBuffer> read(usize, usize) const override
    {
        return Status::unsupported();
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported();
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported();
    }

    Status chmod(u32) override
    {
        return Status::unsupported();
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported();
    }
};

struct CountingOperations final : ModuleFileOperations
{
    usize opens{};

    Status open(ModuleFile&, const ModuleCall&) override
    {
        ++opens;
        return Status::success();
    }

    void release(ModuleFile&) override
    {
    }
};

CountingOperations checked_device, other_device;
ModuleCharRegion *checked_region{}, *other_region{};

void withdraw_device()
{
    CHECK(fs::kernel_module_files.unregister_region(0, checked_region));
}

void reuse_slot()
{
    auto& table = fs::kernel_module_files;
    other_region = table.register_region(0, 201, 0, 1, "other", other_device, nullptr).value();
    CHECK(table.add_node(0, other_region, 0, "name", 0600));
}

void open_uses_the_checked_name()
{
    ChangingNode root, file;
    root.child = &file;
    file.type = fs::NodeType::regular;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService service;
    CHECK(vfs.mount("/tmp", root) && console.start() && service.initialize(vfs, console, scheduler));
    auto process = scheduler.create_user_process(
        "changing-names",
        arch::configured_arch_operations().make_user_context({0x400000, 0x800000, 0})
    );
    CHECK(process && service.activate(process.value()));
    // Created by another CPU and removed again, three times: O_CREAT alone
    // never answers ENOENT for that.
    root.present = false;
    root.vanish = 3;
    auto fd = service.openat(posix::at_FDCWD, "/tmp/name", posix::o_CREAT | posix::o_RDWR);
    CHECK(fd && root.creations == 4 && service.close(fd.value()));
    // The device node the access check saw is withdrawn, and its slot names
    // another device before the open commits.
    auto& table = fs::kernel_module_files;
    checked_region = table.register_region(0, 200, 0, 1, "checked", checked_device, nullptr).value();
    CHECK(checked_region && table.add_node(0, checked_region, 0, "name", 0666));
    const auto slot = table.find_node(-1, "name");
    CHECK(slot);
    file.type = fs::NodeType::device;
    file.device = slot;
    fd = service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR);
    CHECK(fd && checked_device.opens == 1 && service.close(fd.value()));
    file.queries_left = 2; // The path walk's, then the access check's.
    file.after_queries = []
    {
        withdraw_device();
        reuse_slot();
    };
    const auto refused = service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR);
    CHECK(other_region && table.find_node(-1, "name") == slot);
    CHECK(refused.status().code() == StatusCode::no_device && other_device.opens == 0);
    CHECK(table.statistics().files == 0 && table.unregister_region(0, other_region));
    // The first module_device sees an empty slot, but metadata sees its next user.
    checked_region = table.register_region(0, 200, 0, 1, "checked", checked_device, nullptr).value();
    CHECK(checked_region && table.add_node(0, checked_region, 0, "name", 0666));
    file.queries_left = 1;
    file.after_queries = withdraw_device;
    file.withdrawals_left = 1;
    file.on_withdrawn = reuse_slot;
    const auto reused = service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR);
    CHECK(table.find_node(-1, "name") == slot);
    CHECK(reused.status().code() == StatusCode::no_device && other_device.opens == 0);
    CHECK(table.statistics().files == 0 && table.unregister_region(0, other_region));
    // A withdrawn slot on both sides must never pass generation zero to open_node.
    file.withdrawals_left = 2;
    file.identify_withdrawn = true;
    CHECK(service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR).status().code() == StatusCode::no_device);
    CHECK(!file.withdrawals_left && other_device.opens == 0 && table.statistics().files == 0);
    CHECK(table.unregister_region(0, other_region));

    // Reuse after the walk found the slot, before open asks for its identity.
    checked_region = table.register_region(0, 200, 0, 1, "checked", checked_device, nullptr).value();
    CHECK(checked_region && table.add_node(0, checked_region, 0, "name", 0666));
    file.queries_left = 1;
    file.after_queries = []
    {
        withdraw_device();
        auto& modules = fs::kernel_module_files;
        other_region = modules.register_region(0, 201, 0, 1, "other", other_device, nullptr).value();
        CHECK(modules.add_node(0, other_region, 0, "different", 0666));
    };
    const auto renamed = service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR);
    CHECK(table.find_node(-1, "different") == slot && !table.find_node(-1, "name"));
    CHECK(renamed.status().code() == StatusCode::no_device);
    CHECK(checked_device.opens == 1 && other_device.opens == 0 && table.statistics().files == 0);
    CHECK(table.unregister_region(0, other_region));

    // The lookup itself can return a slot that has already changed hands.
    checked_region = table.register_region(0, 200, 0, 1, "checked", checked_device, nullptr).value();
    CHECK(checked_region && table.add_node(0, checked_region, 0, "name", 0666));
    CHECK(vfs.create({}, "/alias", fs::NodeType::symlink, 0777, 0, 0, "/tmp/name"));
    fd = service.openat(posix::at_FDCWD, "/alias", posix::o_RDWR);
    CHECK(fd && checked_device.opens == 2 && service.close(fd.value()));
    root.after_lookup = file.after_queries;
    CHECK(service.openat(posix::at_FDCWD, "/alias", posix::o_RDWR).status().code() == StatusCode::no_device);
    CHECK(table.find_node(-1, "different") == slot && !root.present);
    CHECK(checked_device.opens == 2 && other_device.opens == 0 && table.statistics().files == 0);

    // The name leads to another node after the walk; the slot now answers for its next user.
    ChangingNode successor;
    successor.type = fs::NodeType::device;
    successor.device = slot;
    root.after_lookup = nullptr;
    root.present = true;
    root.next_child = &successor;
    CHECK(service.openat(posix::at_FDCWD, "/tmp/name", posix::o_RDWR).status().code() == StatusCode::no_device);
    CHECK(root.child == &successor && other_device.opens == 0 && table.statistics().files == 0);
    CHECK(table.unregister_region(0, other_region));
}

#ifdef OK_HOST_PATH_METRICS
static void truncate_hold()
{
    auto scheduler = std::make_unique<sched::Scheduler>();
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    driver::ConsoleDriver console;
    posix::PosixService service;
    CHECK(console.start() && service.initialize(*vfs, console, *scheduler));
    CHECK(vfs->create("/held", fs::NodeType::regular));
    posix::PosixService::Truncation pending;
    fs::path_metrics = {};
    CHECK(service.truncate("/held", 7, &pending).code() == StatusCode::would_block);
    CHECK(pending.node && fs::path_metrics.ram_retains == 1 && !fs::path_metrics.ram_releases);
    CHECK(service.rename("/held", "/moved"));
    CHECK(service.finish_truncate(pending, 7) && !pending.node);
    CHECK(service.stat("/moved").value().size == 7);
}
#endif

int main()
{
#ifdef OK_HOST_PATH_METRICS
    truncate_hold();
#endif
    open_uses_the_checked_name();
    descriptors();
    path_cleanup();
    directory_descriptors();
    symlink_publication();
    namespace_errors();
    retained_payload_cleanup();
    ram_listing_storage();
    std::puts(
        "PASS checked VFS models: metadata/lookup errors, append/seek offsets, explicit cleanup, cwd pins and no "
        "mutation after admission failure; retained payload priority/reentry/success status and independent RAM "
        "listings 0/64"
    );
}
