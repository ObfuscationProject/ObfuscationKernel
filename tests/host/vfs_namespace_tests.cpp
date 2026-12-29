#include "ok/fs/unix.hpp"
#include "ok/fs/vfs.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x);                                                       \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)
using namespace ok;
using namespace ok::fs;

static_assert(blocks_for_size(0) == 0 && blocks_for_size(1) == 1);
static_assert(blocks_for_size(512) == 1 && blocks_for_size(513) == 2);
static_assert(blocks_for_size(0xfffffe00u) == 8388607);
static_assert(blocks_for_size(0xfffffe01u) == 8388608 && blocks_for_size(0xffffffffu) == 8388608);
static_assert(blocks_for_size(~usize{0}) == (u64{1} << (sizeof(usize) * 8 - 9)));

std::span<const std::byte> bytes(const char* s)
{
    return {reinterpret_cast<const std::byte*>(s), std::strlen(s)};
}

void content(Node& node, const char* s)
{
    auto data = node.read(0, max_file_data);
    CHECK(data && data.value().size == std::strlen(s));
    CHECK(std::memcmp(data.value().data.data(), s, data.value().size) == 0);
}

void path(VirtualFileSystem& vfs, Node& node, std::string_view expected)
{
    auto result = vfs.directory_path(node);
    CHECK(result && result.value().view() == expected);
}

void links_and_replacement()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/tmp/a", NodeType::regular));
    auto* source = vfs.lookup("/tmp/a");
    CHECK(source && source->retain());
    CHECK(source->write(0, bytes("source")));
    CHECK(vfs.link("/tmp/a", "/tmp/b"));
    CHECK(vfs.link("/tmp/a", "/tmp/c"));
    CHECK(vfs.lookup("/tmp/b") == source && source->metadata().link_count == 3);
    CHECK(vfs.rename("/tmp/a", "/tmp/b")); // Same inode keeps both names.
    CHECK(vfs.lookup("/tmp/a") == source && vfs.lookup("/tmp/b") == source);
    CHECK(vfs.create("/tmp/d", NodeType::regular));
    auto* victim = vfs.lookup("/tmp/d");
    CHECK(victim && victim->retain());
    CHECK(victim->write(0, bytes("victim")));
    CHECK(vfs.rename("/tmp/a", "/tmp/d"));
    CHECK(!vfs.lookup("/tmp/a") && vfs.lookup("/tmp/d") == source);
    CHECK(victim->metadata().link_count == 0 && source->metadata().link_count == 3);
    content(*victim, "victim");
    CHECK(victim->write(0, bytes("Victim")));
    content(*source, "source");
    CHECK(vfs.unlink("/tmp/b"));
    CHECK(source->metadata().link_count == 2);
    CHECK(vfs.unlink("/tmp/c"));
    CHECK(source->metadata().link_count == 1);
    CHECK(vfs.unlink("/tmp/d"));
    CHECK(source->metadata().link_count == 0);
    for (int i = 0; i < 400; ++i)
    {
        CHECK(vfs.create("/tmp/reuse", NodeType::regular));
        auto scoped = vfs.resolve({}, "/tmp/reuse");
        CHECK(scoped && scoped.value().node() != source && scoped.value().node() != victim);
        CHECK(scoped.value().release());
        CHECK(vfs.unlink("/tmp/reuse"));
    }
    content(*source, "source");
    content(*victim, "Victim");
    CHECK(source->release() && victim->release());
    for (int i = 0; i < 400; ++i)
    {
        CHECK(vfs.create("/tmp/reuse", NodeType::regular));
        CHECK(vfs.unlink("/tmp/reuse"));
    }
    CHECK(!vfs.link("/tmp", "/alias"));
}

void directory_topology()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/a", NodeType::directory));
    CHECK(vfs.create("/b", NodeType::directory));
    auto *a = vfs.lookup("/a"), *b = vfs.lookup("/b");
    CHECK(vfs.create("/a/sub", NodeType::directory));
    CHECK(vfs.create("/a/sub/child", NodeType::directory));
    auto *sub = vfs.lookup("/a/sub"), *child = vfs.lookup("/a/sub/child");
    CHECK(sub->retain() && child->retain());
    path(vfs, *child, "/a/sub/child");
    CHECK(a->metadata().link_count == 3 && b->metadata().link_count == 2);
    CHECK(vfs.rename("/a/sub", "/a/longer-name"));
    CHECK(a->metadata().link_count == 3);
    path(vfs, *sub, "/a/longer-name");
    CHECK(vfs.rename("/a/longer-name", "/b/moved"));
    CHECK(a->metadata().link_count == 2 && b->metadata().link_count == 3);
    CHECK(vfs.lookup("/b/moved/..") == b);
    path(vfs, *child, "/b/moved/child");
    CHECK(!vfs.rename("/b", "/b/moved/child/cycle"));
    CHECK(vfs.lookup("/b/moved") == sub);
    CHECK(vfs.create("/a/empty", NodeType::directory));
    auto* empty = vfs.lookup("/a/empty");
    CHECK(empty->retain());
    CHECK(vfs.rename("/b/moved", "/a/empty"));
    CHECK(empty->metadata().link_count == 0 && !vfs.directory_path(*empty));
    CHECK(a->metadata().link_count == 3 && b->metadata().link_count == 2);
    path(vfs, *child, "/a/empty/child");
    CHECK(vfs.lookup("/a/empty/..") == a);
    CHECK(vfs.create("/a/nonempty", NodeType::directory));
    CHECK(vfs.create("/a/nonempty/file", NodeType::regular));
    CHECK(vfs.rename("/a/empty", "/a/nonempty").code() == StatusCode::not_empty);
    CHECK(vfs.rename("/a/empty", "/a/nonempty/file").code() == StatusCode::not_directory);
    CHECK(vfs.rename("/a/nonempty/file", "/a/empty").code() == StatusCode::is_directory);
    CHECK(vfs.lookup("/a/empty") == sub && vfs.lookup("/a/empty/child") == child);
    CHECK(vfs.rmdir("/a/empty/child"));
    CHECK(!vfs.directory_path(*child));
    CHECK(child->release());
    CHECK(vfs.rmdir("/a/empty"));
    CHECK(!vfs.directory_path(*sub));
    CHECK(sub->release());
    CHECK(empty->release());
}

void mounts_and_capacity()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    auto foreign_storage = std::make_unique<VirtualFileSystem>();
    auto& foreign = *foreign_storage;
    CHECK(vfs.create("/parent", NodeType::directory));
    CHECK(vfs.create("/parent/mount", NodeType::directory));
    CHECK(vfs.create("/other", NodeType::directory));
    auto* covered = vfs.lookup("/parent/mount");
    CHECK(covered->retain());
    CHECK(foreign.create("/file", NodeType::regular));
    CHECK(foreign.create("/dir", NodeType::directory));
    CHECK(vfs.mount("/parent/mount", *foreign.lookup("/")));
    CHECK(vfs.mount("/other", *foreign.lookup("/")));
    CHECK(!vfs.directory_path(*covered));
    path(vfs, *vfs.lookup("/parent/mount/dir"), "/parent/mount/dir");
    CHECK(vfs.link("/parent/mount/file", "/other/alias").code() == StatusCode::cross_device);
    CHECK(vfs.rename("/parent/mount/file", "/other/moved").code() == StatusCode::cross_device);
    CHECK(vfs.link("/parent/mount/file", "/tmp/alias").code() == StatusCode::cross_device);
    CHECK(vfs.rename("/parent/mount", "/moved").code() == StatusCode::busy);
    CHECK(vfs.rename("/parent", "/moved").code() == StatusCode::busy);
    CHECK(vfs.create("/tmp/replacement", NodeType::regular));
    CHECK(vfs.rename("/tmp/replacement", "/parent/mount").code() == StatusCode::busy);
    CHECK(vfs.rename("/tmp/replacement", "/parent").code() == StatusCode::busy);
    CHECK(vfs.unlink("/tmp/replacement"));
    CHECK(vfs.create("/full", NodeType::directory));
    for (unsigned i = 0; i < indexed_child_nodes; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/full/d%u", i);
        CHECK(vfs.create(name, NodeType::directory));
    }
    CHECK(vfs.create("/tmp/source", NodeType::directory));
    // A directory takes more names than its index holds.
    CHECK(vfs.rename("/tmp/source", "/full/further"));
    CHECK(!vfs.lookup("/tmp/source") && vfs.lookup("/full/further"));
    CHECK(vfs.rename("/full/d0", "/full/renamed"));
    CHECK(!vfs.lookup("/full/d0") && vfs.lookup("/full/renamed"));
    CHECK(covered->release());
}

void independent_buffer_reuse()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/tmp/old", NodeType::regular));
    CHECK(vfs.write_file("/tmp/old", bytes("previous contents")));
    CHECK(vfs.unlink("/tmp/old"));
    CHECK(vfs.create("/tmp/new", NodeType::regular));
    auto fresh = vfs.resolve({}, "/tmp/new");
    CHECK(fresh && fresh.value().node()->write(16, bytes("x")));
    auto zero = fresh.value().node()->read(0, 17);
    CHECK(zero && zero.value().size == 17);
    for (unsigned i = 0; i < 16; ++i)
    {
        CHECK(zero.value().data[i] == std::byte{});
    }
    CHECK(fresh.value().release() && vfs.unlink("/tmp/new"));
    CHECK(vfs.create("/tmp/early-directory", NodeType::directory));
    for (unsigned i = 0; i < max_ram_file_buffers; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "/tmp/f%u", i);
        CHECK(vfs.create(name, NodeType::regular));
    }
    CHECK(vfs.rmdir("/tmp/early-directory"));
    CHECK(vfs.unlink("/tmp/f31"));
    CHECK(vfs.create("/tmp/reclaimed", NodeType::regular));
    CHECK(vfs.write_file("/tmp/reclaimed", bytes("new buffer")));
}

std::vector<std::string> names(VirtualFileSystem& vfs, std::string_view path)
{
    std::vector<std::string> out;
    auto page = vfs.list(path);
    CHECK(page);
    for (usize i = 0; i < page.value().count; ++i)
    {
        out.emplace_back(page.value().entries[i].name.view());
    }
    return out;
}

// Entries are list records: a node's own for its first name, pooled ones for
// further hard links. Names keep creation order across unlink, link and rename.
void entry_records()
{
    using Names = std::vector<std::string>;
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/a", NodeType::directory) && vfs.create("/b", NodeType::directory));
    for (auto path : {"/a/1", "/a/2", "/a/3"})
    {
        CHECK(vfs.create(path, NodeType::regular));
    }
    CHECK(vfs.link("/a/2", "/b/two") && vfs.link("/a/2", "/a/4"));
    CHECK(vfs.stat("/b/two").value().link_count == 3);
    CHECK(vfs.unlink("/a/2")); // The node's own record goes; the pooled ones stay.
    CHECK((names(vfs, "/a") == Names{"1", "3", "4"}) && vfs.stat("/a/4").value().link_count == 2);
    CHECK(vfs.link("/b/two", "/a/5")); // Takes the free own record again.
    CHECK(vfs.rename("/a/1", "/b/one") && vfs.rename("/a/5", "/b/one"));
    CHECK((names(vfs, "/a") == Names{"3", "4"}) && (names(vfs, "/b") == Names{"two", "one"}));
    CHECK(vfs.unlink("/a/4") && vfs.unlink("/a/3") && names(vfs, "/a").empty());
    CHECK(vfs.create("/a/last", NodeType::regular) && names(vfs, "/a") == Names{"last"});
    CHECK(vfs.rename("/a", "/b/moved") && names(vfs, "/b/moved") == Names{"last"});
    path(vfs, *vfs.lookup("/b/moved"), "/b/moved");
    // The extra-link pool: exhaustion is ENOSPC without effect, a removal frees one.
    CHECK(vfs.create("/links", NodeType::directory) && vfs.create("/source", NodeType::regular));
    const auto name = [](usize i) { return "/links/l" + std::to_string(i); };
    CHECK(vfs.stat("/b/one").value().link_count == 2); // One pooled record is in use here.
    for (usize i = 0; i + 1 < max_ram_link_entries; ++i)
    {
        CHECK(vfs.link("/source", name(i)));
    }
    CHECK(vfs.link("/source", "/b/more").code() == StatusCode::no_space);
    CHECK(!vfs.lookup("/b/more") && vfs.stat("/source").value().link_count == max_ram_link_entries);
    CHECK(vfs.rename(name(0), "/b/kept")); // A rename needs no record.
    CHECK(vfs.unlink(name(1)) && vfs.link("/source", "/b/more"));
}

void statistics()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    const auto now = [&] { return vfs.lookup("/tmp")->filesystem_statistics().value(); };
    const auto empty = now();
    CHECK(empty.files == built_in_ram_nodes && empty.free_files == built_in_ram_nodes - 3 && empty.name_max == 255);
    CHECK(empty.blocks == max_ram_file_buffers && empty.free_blocks == max_ram_file_buffers);
    CHECK(vfs.create("/tmp/f", NodeType::regular) && vfs.create("/tmp/d", NodeType::directory));
    CHECK(now().free_files == empty.free_files - 2 && now().free_blocks == empty.free_blocks - 1);
    auto held = vfs.resolve({}, "/tmp/f");
    CHECK(held);
    CHECK(vfs.unlink("/tmp/f") && vfs.rmdir("/tmp/d") && now().free_files == empty.free_files - 1);
    CHECK(held.value().release() && now().free_files == empty.free_files && now().free_blocks == empty.free_blocks);
}

void object_starts_and_root_boundaries()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/jail", NodeType::directory));
    CHECK(vfs.create("/jail/child", NodeType::directory));
    CHECK(vfs.create("/jail/data", NodeType::regular));
    CHECK(vfs.create({}, "/jail/absolute", NodeType::symlink, 0777, 0, 0, "/data"));
    auto root = vfs.resolve({}, "/jail");
    auto start = vfs.resolve({}, "/jail/child");
    CHECK(root && start);
    const ResolveContext context{.root = root.value().handle(), .start = start.value().handle()};
    auto up = vfs.resolve(context, "../../..");
    CHECK(up && up.value().node() == root.value().node());
    auto target = vfs.resolve(context, "/absolute");
    CHECK(target && target.value().node() == vfs.lookup("/jail/data"));
    CHECK(vfs.create("/covered", NodeType::directory));
    CHECK(vfs.create("/covered/private", NodeType::regular));
    auto held = vfs.resolve({}, "/covered");
    auto foreign = std::make_unique<VirtualFileSystem>();
    CHECK(foreign->create("/public", NodeType::regular));
    CHECK(vfs.create({}, "/alias", NodeType::symlink, 0777, 0, 0, "/covered"));
    CHECK(vfs.mount("/alias", *foreign->lookup("/")).code() == StatusCode::too_many_symlinks);
    CHECK(vfs.mount("/alias/child", *foreign->lookup("/")).code() == StatusCode::too_many_symlinks);
    CHECK(vfs.mount("/covered", *foreign->lookup("/")));
    const ResolveContext previous{.start = held.value().handle()};
    CHECK(vfs.resolve(previous, "private"));
    CHECK(!vfs.resolve(previous, "public"));
    CHECK(!vfs.resolve({}, "/covered/private"));
    CHECK(vfs.resolve({}, "/covered/public"));
    CHECK(vfs.create(previous, "new", NodeType::regular, 0644, 0, 0));
    CHECK(vfs.resolve(previous, "new") && !vfs.resolve({}, "/covered/new"));
    CHECK(!vfs.directory_path(*held.value().node(), held.value().handle().mount_id));
    auto opened = vfs.create_file(previous, "opened", 0644, 0, 0, true);
    CHECK(opened && opened.value().node()->write(0, bytes("original")));
    CHECK(vfs.remove(previous, "opened", false));
    CHECK(vfs.create(previous, "opened", NodeType::regular, 0644, 0, 0));
    auto replacement = vfs.resolve(previous, "opened");
    CHECK(replacement && replacement.value().node() != opened.value().node());
    content(*opened.value().node(), "original");
}

// A recycling provider must transfer a retain before returning from lookup.
// Its attempted reuse in that handoff is rejected while the reference lives.
class RetainedLookupNode final : public Node
{
public:
    explicit RetainedLookupNode(std::string_view name, NodeType type)
        : name_(name)
        , type_(type)
    {
    }

    std::string_view name() const override
    {
        return name_;
    }

    Metadata metadata() const override
    {
        Metadata result{};
        result.type = type_;
        result.mode = type_ == NodeType::directory ? 0755u : 0644u;
        result.link_count = 1;
        return result;
    }

    Result<Metadata> query_metadata() const override
    {
        if (requires_retain && !references)
        {
            return Status::fault("recycled node was read without a retain");
        }
        return metadata();
    }

    Result<FileBuffer> read(usize, usize) const override
    {
        return FileBuffer{};
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported("model is read-only");
    }

    Status retain() override
    {
        ++references;
        return {};
    }

    Status release() override
    {
        if (!references)
        {
            return Status::bad_descriptor("model node not retained");
        }
        --references;
        return {};
    }

    Node* lookup(std::string_view child) override
    {
        ++bare_lookups;
        return find(child);
    }

    Result<Node*> lookup_child_retained(std::string_view child) override
    {
        ++retained_lookups;
        auto* node = find(child);
        if (!node)
        {
            return Status::not_found("model child absent");
        }
        if (auto status = node->retain(); !status)
        {
            return status;
        }
        auto& target = static_cast<RetainedLookupNode&>(*node);
        ++target.reuse_attempts;
        if (!target.references)
        {
            ++target.unsafe_reuses;
        }
        return node;
    }

    Status create(std::string_view, NodeType) override
    {
        return Status::unsupported("model is read-only");
    }

    Status chmod(u32) override
    {
        return Status::unsupported("model is read-only");
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported("model is read-only");
    }

    RetainedLookupNode* parent{};
    RetainedLookupNode* sub{};
    RetainedLookupNode* file{};
    bool requires_retain{};
    usize references{}, retained_lookups{}, bare_lookups{}, reuse_attempts{}, unsafe_reuses{};

private:
    Node* find(std::string_view child)
    {
        if (child == "..")
        {
            return parent ? parent : this;
        }
        if (child == "sub")
        {
            return sub;
        }
        if (child == "file")
        {
            return file;
        }
        return nullptr;
    }

    std::string_view name_;
    NodeType type_;
};

void retained_provider_handoff_model()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/mount", NodeType::directory));
    RetainedLookupNode root("/", NodeType::directory);
    RetainedLookupNode sub("sub", NodeType::directory);
    RetainedLookupNode file("file", NodeType::regular);
    root.parent = &root;
    root.sub = &sub;
    root.file = &file;
    sub.parent = &root;
    sub.requires_retain = true;
    file.requires_retain = true;
    CHECK(vfs.mount("/mount", root));
    {
        auto reference = vfs.resolve({}, "/mount/sub/../file");
        CHECK(reference && reference.value().node() == &file);
        CHECK(file.references == 1 && sub.references == 0 && root.references == 0);
        CHECK(reference.value().release());
    }
    CHECK(!file.references);
    auto rejected = vfs.resolve({}, "/mount/file/other");
    CHECK(!rejected && rejected.status().code() == StatusCode::not_directory);
    CHECK(!file.references && !sub.references && !root.references);
    CHECK(root.retained_lookups >= 3 && sub.retained_lookups == 1);
    CHECK(!root.bare_lookups && !sub.bare_lookups);
    CHECK(file.reuse_attempts >= 2 && !file.unsafe_reuses && !sub.unsafe_reuses);
}

void path_limits()
{
    static_assert(sizeof(PathString) < 256);
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    std::string path;
    for (int i = 0; i < 16; ++i)
    {
        path += "/" + std::string(i == 15 ? 254 : 255, 'a' + i);
        CHECK(vfs.create(path, NodeType::directory));
    }
    CHECK(path.size() == 4095);
    {
        MountNamespace mounts;
        CHECK(mounts.mount(path, {}) && mounts.lookup_mount(path));
        CHECK(mounts.mount(path + "/", {}).code() == StatusCode::name_too_long);
        CHECK(mounts.mount("/" + std::string(256, 'x'), {}).code() == StatusCode::name_too_long);
        RamNode configured;
        FileBuffer buffer{};
        CHECK(configured.configure("manual", NodeType::symlink, &buffer));
        CHECK(configured.write(0, bytes("abc")));
        std::array<std::byte, 2> part{};
        CHECK(configured.read_link(part).value() == 2 && !std::memcmp(part.data(), "ab", 2));
    }
    CHECK(vfs.mount_ram_owned(path + "/").status().code() == StatusCode::name_too_long);
    auto dir = vfs.resolve({}, path);
    CHECK(dir && vfs.directory_path(*dir.value().node()).value() == path);
    const ResolveContext start{.start = dir.value().handle()};
    CHECK(vfs.create(start, "d", NodeType::directory, 0755, 0, 0));
    auto child = vfs.resolve(start, "d");
    CHECK(child && vfs.directory_path(*child.value().node()).status().code() == StatusCode::name_too_long);
    CHECK(child.value().release() && vfs.remove(start, "d", true));
    CHECK(vfs.stat(path + "/").status().code() == StatusCode::name_too_long);
    CHECK(vfs.create("/" + std::string(256, 'x'), NodeType::regular).code() == StatusCode::name_too_long);
    CHECK(vfs.create({}, "/long", NodeType::symlink, 0777, 0, 0, path));
    CHECK(vfs.stat("/long") && vfs.stat("/long/").status().code() == StatusCode::name_too_long);
    CHECK(vfs.create({}, "/too", NodeType::symlink, 0777, 0, 0, path + "/").code() == StatusCode::name_too_long);
    CHECK(!vfs.stat("/too"));
    auto link = vfs.resolve({}, "/long", FinalComponent::no_follow);
    CHECK(link && vfs.unlink("/long"));
    for (int round = 0; round < 2; ++round)
    {
        for (int i = 0; i < 200; ++i)
        {
            CHECK(vfs.create({}, "/tmp/l" + std::to_string(i), NodeType::symlink, 0777, 0, 0, path.substr(0, 512)));
        }
        CHECK(vfs.stat("/tmp/l199"));
        for (int i = 0; i < 200; ++i)
        {
            CHECK(vfs.unlink("/tmp/l" + std::to_string(i)));
        }
    }
    auto tail = link.value().node()->read(511, 3584);
    CHECK(tail && tail.value().size == 3584 && !std::memcmp(tail.value().data.data(), path.data() + 511, 3584));
    CHECK(link.value().release());
    auto mounted = vfs.mount_ram_owned(path);
    CHECK(mounted && vfs.directory_path(*vfs.lookup(path)).value() == path);
    MountSnapshot snapshot{};
    CHECK(vfs.mount_snapshot(1, snapshot).code() == StatusCode::name_too_long);
    CHECK(vfs.mount_ram_owned(path + "a").status().code() == StatusCode::name_too_long);
    {
        std::array<PathString, parked_path_pages> parked;
        for (auto& name : parked)
        {
            CHECK(name.assign_parked(path));
        }
        PathString more;
        CHECK(more.assign_parked(path).code() == StatusCode::no_memory && more.assign_parked("/short"));
        CHECK(more.assign(path)); // Calls that finish still have pages.
    }
    std::array<PathString, path_pages.size()> all;
    for (auto& name : all)
    {
        CHECK(name.assign(path));
    }
    PathString blocked;
    CHECK(blocked.assign(path).code() == StatusCode::no_memory);
    CHECK(all.front().view() == path);
    all.front().clear();
    CHECK(blocked.assign(path));
}

int main()
{
    path_limits();
    object_starts_and_root_boundaries();
    independent_buffer_reuse();
    links_and_replacement();
    directory_topology();
    mounts_and_capacity();
    entry_records();
    statistics();
    retained_provider_handoff_model();
    std::puts(
        "PASS RAM namespace: hard links, retained replacement/unlink, inode reuse, directory moves, live paths, "
        "mounts, capacity, entry records, statistics and retained provider handoff model"
    );
}
