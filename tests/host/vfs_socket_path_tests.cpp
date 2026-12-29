// Hosted socket path ownership tests (RAM namespace and provider socket inodes); no guest execution.
#include "ok/fs/vfs.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <type_traits>

using namespace ok;
using namespace ok::fs;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "socket VFS:%d: %s\n", __LINE__, #__VA_ARGS__);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

static_assert(!std::is_copy_constructible_v<SocketPathReference>);
static_assert(std::is_move_constructible_v<SocketPathReference>);
static_assert(!std::is_move_assignable_v<SocketPathReference>);
static_assert(mode_for(NodeType::socket, 0620) == (mode_socket | 0620));

namespace
{
ResolveContext ids(u32 uid, u32 gid)
{
    return {.credentials = {uid, gid}, .check_search = true};
}

void metadata_permissions_and_rebind()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/run", NodeType::directory));
    auto mount = vfs.mount_ram_owned("/run", 02777, 0, 42);
    CHECK(mount && vfs.ram_mount_count() == 1);
    const auto owner = ids(100, 200);
    auto bound = vfs.create_socket(owner, "/run/service", 0620);
    CHECK(bound && bound.value().valid() && vfs.socket_path_reference_count() == 1);
    auto metadata = vfs.query_metadata(*bound.value().get());
    CHECK(metadata && metadata.value().type == NodeType::socket);
    CHECK(metadata.value().mode == (mode_socket | 0620));
    CHECK(metadata.value().uid == 100 && metadata.value().gid == 42);
    CHECK(metadata.value().size == 0 && metadata.value().blocks == 0 && metadata.value().link_count == 1);
    CHECK(metadata.value().attributes.has(Attribute::inode) && metadata.value().attributes.has(Attribute::device));
    const auto original_inode = metadata.value().attributes.inode;
    CHECK(!bound.value().get()->read(0, 1));
    CHECK(!bound.value().get()->write(0, {}));
    CHECK(!bound.value().get()->truncate(0));
    auto same = vfs.resolve_socket(owner, "/run/service");
    CHECK(same && same.value().same_identity(bound.value()));
    CHECK(vfs.socket_path_reference_count() == 2);
    CHECK(same.value().release() && vfs.socket_path_reference_count() == 1);
    auto group = vfs.resolve_socket(ids(101, 42), "/run/service");
    CHECK(group && group.value().release());
    auto denied = vfs.resolve_socket(ids(101, 43), "/run/service");
    CHECK(!denied && denied.status().code() == StatusCode::denied);
    CHECK(vfs.chmod("/run", 0700));
    auto search_denied = vfs.resolve_socket(owner, "/run/service");
    CHECK(!search_denied && search_denied.status().code() == StatusCode::denied);
    CHECK(!vfs.create_socket(owner, "/run/hidden", 0600));
    CHECK(vfs.chmod("/run", 0755));
    auto parent_write_denied = vfs.create_socket(owner, "/run/no-parent-write", 0600);
    CHECK(!parent_write_denied && parent_write_denied.status().code() == StatusCode::denied);
    auto search_only = vfs.resolve_socket(owner, "/run/service");
    CHECK(search_only && search_only.value().release());
    CHECK(vfs.chmod("/run", 01777));
    CHECK(vfs.create_socket(owner, "/run/service", 0600).status().code() == StatusCode::already_exists);
    CHECK(vfs.create_socket(owner, "/run/trailing/", 0600).status().code() == StatusCode::not_found);
    CHECK(!vfs.resolve({}, "/run/trailing"));
    CHECK(vfs.create_socket(ids(101, 43), "/run/no-write", 0600));
    CHECK(vfs.remove(ids(102, 43), "/run/no-write", false).code() == StatusCode::permission);
    CHECK(vfs.remove(ids(101, 43), "/run/no-write", false));

    const user::Credentials stranger{.uid = 101, .gid = 43, .euid = 101, .egid = 43};
    const user::Credentials caller{.uid = 100, .gid = 200, .euid = 100, .egid = 200};
    CHECK(!bound.value().get()->change_mode(0666, stranger).ok());
    CHECK(bound.value().get()->change_mode(02777, caller).ok());
    CHECK(bound.value().get()->metadata().mode == (mode_socket | 0777));
    CHECK(bound.value().get()->change_mode(0600, user::root_credentials()).ok());
    CHECK(vfs.detach(mount.value()).code() == StatusCode::busy);
    CHECK(vfs.remove(owner, "/run/service", false));
    CHECK(bound.value().get()->metadata().link_count == 0);
    CHECK(!vfs.resolve_socket(owner, "/run/service"));
    auto replacement = vfs.create_socket(owner, "/run/service", 0600);
    CHECK(replacement && !replacement.value().same_identity(bound.value()));
    CHECK(replacement.value().get() != bound.value().get());
    CHECK(replacement.value().get()->metadata().attributes.inode != original_inode);
    CHECK(bound.value().release() && bound.value().release());
    CHECK(vfs.socket_path_reference_count() == 1);
    SocketPathReference moved(std::move(replacement).value());
    CHECK(moved.valid() && !replacement.value().valid());
    const auto replacement_inode = moved.get()->metadata().attributes.inode;
    CHECK(moved.release() && vfs.socket_path_reference_count() == 0);
    auto stale_node = vfs.resolve_socket(owner, "/run/service");
    CHECK(stale_node && stale_node.value().get()->metadata().attributes.inode == replacement_inode);
    CHECK(stale_node.value().release());
    CHECK(vfs.create_socket(owner, "/run/service", 0600).status().code() == StatusCode::already_exists);
    CHECK(vfs.remove(owner, "/run/service", false));
    CHECK(vfs.detach(mount.value()));
    CHECK(vfs.ram_mount_count() == 0 && vfs.ram_detach_count() == 1);
}

class ForeignNode final : public Node
{
public:
    explicit ForeignNode(NodeType type = NodeType::directory)
        : type(type)
    {
    }

    NodeType type;
    ForeignNode* child{};
    ForeignNode* created{}; // returned retained by create_child_retained when set
    usize pins{}, creates{}, writes{};
    mutable usize queries{};
    usize fail_query{};

    std::string_view name() const override
    {
        return type == NodeType::directory ? "/" : "socket";
    }

    Metadata metadata() const override
    {
        return {.type = type, .mode = mode_for(type, 0777)};
    }

    Result<Metadata> query_metadata() const override
    {
        return ++queries == fail_query ? Result<Metadata>{Status::io_error("foreign metadata failure")}
                                       : Result<Metadata>{metadata()};
    }

    const void* filesystem_identity() const override
    {
        return this;
    }

    Status retain() override
    {
        ++pins;
        return {};
    }

    Status release() override
    {
        CHECK(pins);
        --pins;
        return {};
    }

    Status expose_borrowed_identity() override
    {
        return {};
    }

    Node* lookup(std::string_view name) override
    {
        return name == "." || name == ".." ? this : name == "socket" ? child : nullptr;
    }

    Result<FileBuffer> read(usize, usize) const override
    {
        return Status::unsupported();
    }

    Status write(usize, std::span<const std::byte>) override
    {
        ++writes;
        return {};
    }

    Status create(std::string_view, NodeType) override
    {
        ++creates;
        return {};
    }

    Result<Node*> create_child_retained(std::string_view, const InitialNodeAttributes& attributes) override
    {
        ++creates;
        if (!created || attributes.type != NodeType::socket)
        {
            return Status::fault("foreign socket creation failed");
        }
        ++created->pins;
        child = created;
        return static_cast<Node*>(created);
    }

    Status chmod(u32) override
    {
        return {};
    }

    Status chown(u32, u32) override
    {
        return {};
    }
};

// A provider that stores socket inodes (ext4) holds AF_UNIX bindings: the
// binding retains the provider's node and releases it through the provider.
void provider_socket_inodes()
{
    ForeignNode provider, socket(NodeType::socket), made(NodeType::socket);
    provider.child = &socket;
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/foreign", NodeType::directory));
    CHECK(vfs.mount_borrowed("/foreign", provider));
    // A failed provider creation publishes nothing.
    auto failed = vfs.create_socket(ids(100, 100), "/foreign/new", 0600);
    CHECK(!failed && failed.status().code() == StatusCode::fault);
    CHECK(provider.creates == 1 && !provider.writes && !provider.pins && !vfs.socket_path_reference_count());
    // An existing provider socket inode resolves to a retained binding.
    auto resolved = vfs.resolve_socket(ids(100, 100), "/foreign/socket");
    CHECK(resolved && resolved.value().get() == &socket && socket.pins == 1);
    CHECK(vfs.socket_path_reference_count() == 1);
    auto again = vfs.resolve_socket(ids(100, 100), "/foreign/socket");
    CHECK(again && again.value().same_identity(resolved.value()) && socket.pins == 2);
    CHECK(again.value().release() && resolved.value().release());
    CHECK(!socket.pins && !vfs.socket_path_reference_count());
    // A provider creation becomes the binding's reference.
    provider.created = &made;
    auto bound = vfs.create_socket(ids(100, 100), "/foreign/made", 0600);
    CHECK(bound && bound.value().get() == &made && made.pins == 1 && vfs.socket_path_reference_count() == 1);
    CHECK(bound.value().release() && !made.pins && !vfs.socket_path_reference_count());
    CHECK(vfs.create("/run", NodeType::directory));
    auto long_ram = vfs.create_socket(ids(0, 0), "/run/socket-name-longer-than-thirty-one-bytes", 0600);
    CHECK(long_ram && long_ram.value().release());
    const auto socket_name = "/run/" + std::string(255, 's');
    CHECK(vfs.create_socket(ids(0, 0), socket_name, 0600));
    CHECK(vfs.resolve_socket(ids(0, 0), socket_name));
    CHECK(vfs.create_socket(ids(0, 0), socket_name + "s", 0600).status().code() == StatusCode::name_too_long);
    provider.queries = 0;
    provider.fail_query = 1;
    auto ram = vfs.mount_ram_owned("/foreign");
    CHECK(!ram && ram.status().code() == StatusCode::io_error);
    CHECK(!provider.pins && !vfs.ram_mount_count() && !vfs.ram_detach_count());
}

void publication_cleanup_and_stale_mounts()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/run", NodeType::directory));
    CHECK(vfs.create("/run/covered", NodeType::regular));
    auto underlying = vfs.stat("/run/covered");
    CHECK(underlying);
    CHECK(!vfs.mount_ram_owned("/missing"));
    CHECK(!vfs.mount_ram_owned("/run/covered"));
    CHECK(!vfs.ram_mount_count() && !vfs.ram_detach_count());
    auto mount = vfs.mount_ram_owned("/run", 0777);
    CHECK(mount);
    CHECK(!vfs.resolve({}, "/run/covered"));
    CHECK(vfs.create("/run/sub", NodeType::directory));
    auto file = vfs.create_file({}, "/run/sub/held", 0600, 0, 0, false);
    CHECK(file);
    const std::array<std::byte, 1> data{std::byte{'x'}};
    CHECK(file.value().node()->write(0, data));
    auto directory = vfs.resolve({}, "/run/sub");
    CHECK(directory);
    const auto stale = directory.value().handle();
    auto socket = vfs.create_socket(ids(100, 100), "/run/service", 0600);
    CHECK(socket);
    CHECK(vfs.detach(mount.value()).code() == StatusCode::busy);
    CHECK(socket.value().release());
    CHECK(vfs.detach(mount.value()));
    CHECK(vfs.ram_mount_count() == 0 && vfs.ram_detach_count() == 1);
    CHECK(file.value().node()->metadata().link_count == 0);
    CHECK(file.value().node()->read(0, 1).value().data[0] == std::byte{'x'});
    CHECK(!vfs.resolve({.start = stale}, "held"));
    CHECK(!vfs.resolve({.start = stale}, "/run/covered"));
    CHECK(file.value().release() && directory.value().release());
    CHECK(vfs.stat("/run/covered").value().attributes.inode == underlying.value().attributes.inode);
    CHECK(vfs.detach(mount.value()).code() == StatusCode::bad_descriptor);
    for (usize id = 2; id <= 8; ++id)
    {
        auto next = vfs.mount_ram_owned("/run");
        CHECK(next && next.value().id() == id);
        CHECK(vfs.detach(next.value()));
    }
    CHECK(vfs.mount_ram_owned("/run").status().code() == StatusCode::no_memory);
    CHECK(vfs.ram_mount_count() == 0 && vfs.ram_detach_count() == 8);
    CHECK(vfs.stat("/run/covered"));
}

void sockets_do_not_use_file_buffers_and_failed_creation_reclaims()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/run", NodeType::directory));
    auto mount = vfs.mount_ram_owned("/run");
    CHECK(mount);
    for (usize i = 0; i < max_ram_file_buffers; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/tmp/f%zu", i);
        CHECK(vfs.create(path, NodeType::regular));
    }
    CHECK(!vfs.create("/tmp/no-buffer", NodeType::regular));
    CHECK(vfs.create("/run/sub", NodeType::directory));
    for (usize i = 0; i < indexed_child_nodes - 1; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/run/s%zu", i);
        auto socket = vfs.create_socket({}, path, 0600);
        CHECK(socket && socket.value().release());
    }
    // More names than the directory's index holds.
    auto further = vfs.create_socket({}, "/run/further", 0600);
    CHECK(further && further.value().release());
    CHECK(!vfs.socket_path_reference_count());
    for (usize i = 0; i < 16; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/run/sub/s%zu", i);
        auto socket = vfs.create_socket({}, path, 0600);
        CHECK(socket && socket.value().release());
    }
    CHECK(vfs.detach(mount.value()));
    CHECK(!vfs.socket_path_reference_count() && !vfs.ram_mount_count());
    CHECK(vfs.unlink("/tmp/f0"));
    CHECK(vfs.create("/tmp/reclaimed", NodeType::regular));
}

void exhausted_node_publication_has_no_namespace_effect()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/run", NodeType::directory));
    const auto inode = vfs.stat("/run").value().attributes.inode;
    // Full directories of indexed_child_nodes entries: /tmp/d0 holds d0's 64, and so on.
    usize free = vfs.lookup("/tmp")->filesystem_statistics().value().free_files;
    CHECK(free == built_in_ram_nodes - 4);
    for (usize i = 0; free; ++i)
    {
        char path[32];
        std::snprintf(path, sizeof(path), "/tmp/d%zu", i);
        CHECK(vfs.create(path, NodeType::directory));
        --free;
        for (usize j = 0; free && j < indexed_child_nodes; ++j, --free)
        {
            std::snprintf(path, sizeof(path), "/tmp/d%zu/e%zu", i, j);
            CHECK(vfs.create(path, NodeType::directory));
        }
    }
    CHECK(vfs.lookup("/tmp")->filesystem_statistics().value().free_files == 0);
    CHECK(vfs.create("/tmp/full", NodeType::directory).code() == StatusCode::no_space);
    CHECK(vfs.create_socket({}, "/tmp/full", 0600).status().code() == StatusCode::no_space);
    CHECK(vfs.mount_ram_owned("/run").status().code() == StatusCode::no_space);
    CHECK(!vfs.ram_mount_count() && !vfs.ram_detach_count() && !vfs.socket_path_reference_count());
    CHECK(vfs.stat("/run").value().attributes.inode == inode);
    CHECK(vfs.rmdir("/tmp/d0/e0"));
    auto mounted = vfs.mount_ram_owned("/run");
    CHECK(mounted && mounted.value().id() == 1);
    CHECK(vfs.detach(mounted.value()));
}

// /run is a RAM mount: a root service makes a runtime directory and gives it to its user.
void directories_and_files_change_owner()
{
    auto storage = std::make_unique<VirtualFileSystem>();
    auto& vfs = *storage;
    CHECK(vfs.create("/run", NodeType::directory));
    auto mount = vfs.mount_ram_owned("/run", 0755, 0, 0);
    CHECK(mount);
    const user::Credentials root = user::root_credentials();
    const user::Credentials owner{.uid = 1001, .gid = 1001, .euid = 1001, .egid = 1001};
    CHECK(vfs.create("/run/1001", NodeType::directory) && vfs.chmod("/run/1001", 0700));
    auto directory = vfs.resolve({}, "/run/1001");
    CHECK(directory);
    auto* node = directory.value().node();
    CHECK(vfs.create_socket(ids(1001, 1001), "/run/1001/wayland-0", 0600).status().code() == StatusCode::denied);
    CHECK(node->change_owner(1001, 1001, owner).status().code() == StatusCode::permission);
    CHECK(node->metadata().uid == 0 && node->metadata().gid == 0);
    CHECK(node->change_owner(1001, 1001, root).ok());
    CHECK(
        node->metadata().uid == 1001 && node->metadata().gid == 1001 && node->metadata().mode == (mode_directory | 0700)
    );
    CHECK(node->change_owner(1002, ~u32{0}, owner).status().code() == StatusCode::permission);
    auto socket = vfs.create_socket(ids(1001, 1001), "/run/1001/wayland-0", 0600);
    CHECK(socket && socket.value().release());
    CHECK(vfs.create_socket(ids(1002, 1002), "/run/1001/other", 0600).status().code() == StatusCode::denied);
    CHECK(node->change_owner(~u32{0}, 7, root).ok());
    CHECK(node->metadata().uid == 1001 && node->metadata().gid == 7);

    // A new owner never inherits the old one's set-ID bits; the same owner keeps them.
    CHECK(vfs.create("/run/tool", NodeType::regular));
    auto file = vfs.resolve({}, "/run/tool");
    CHECK(file && file.value().node()->change_mode(06755, root).ok());
    CHECK(file.value().node()->change_owner(0, ~u32{0}, root).ok());
    CHECK((file.value().node()->metadata().mode & 07777) == 06755);
    CHECK(file.value().node()->change_owner(1001, 1001, root).ok());
    CHECK((file.value().node()->metadata().mode & 07777) == 0755 && file.value().node()->metadata().uid == 1001);
}
} // namespace

int main()
{
    directories_and_files_change_owner();
    metadata_permissions_and_rebind();
    provider_socket_inodes();
    publication_cleanup_and_stale_mounts();
    sockets_do_not_use_file_buffers_and_failed_creation_reclaims();
    exhausted_node_publication_has_no_namespace_effect();
    std::puts("VFS_SOCKET_PATH_PASS metadata=1 permissions=1 rebind=1 ownership=1 chown=1 cleanup=1 hosted=1 guest=0");
}
