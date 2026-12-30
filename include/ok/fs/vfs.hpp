#pragma once

#include "ok/arch/bytes.hpp"
#include "ok/core/fixed.hpp"
#include "ok/core/path.hpp"
#include "ok/core/types.hpp"
#include "ok/fs/attributes.hpp"
#include "ok/fs/control_node.hpp"
#include "ok/fs/display_node.hpp"
#include "ok/fs/mode_change.hpp"
#include "ok/fs/module_device.hpp"
#include "ok/fs/mount_retention.hpp"
#include "ok/fs/mount_snapshot.hpp"
#include "ok/fs/notice.hpp"
#include "ok/fs/persistent_sync_profile.hpp"
#include "ok/fs/terminal_node.hpp"
#include "ok/sched/wait_registration.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/smp.hpp"
#include "ok/user/native_shared_file_handle.hpp"
#include "ok/user/user.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace ok::fs
{

// Pathname components and directory entries otherwise hold up to 255 bytes,
// ext4's (and Linux's NAME_MAX) limit; each filesystem refuses names beyond
// its own capacity with ENAMETOOLONG.
inline constexpr usize max_name_length = 255;
inline constexpr usize name_capacity = max_name_length + 1;
inline constexpr usize max_path_segment = name_capacity;
// Entries per DirectoryListing page. A directory with more entries is read in
// pages through Node::list_from; list() of such a directory fails with
// overflow. 32 entries of 255-byte names keep a page (12.6 KiB) near the old
// 64-entry, 31-byte page (10.5 KiB) on the 64 KiB kernel entry stacks.
inline constexpr usize directory_listing_capacity = 32;
// The RAM namespace's pools, shared by every RAM filesystem of one VFS.
// Exhaustion is ENOSPC, as on tmpfs. The first nodes are part of the VFS; the
// others come in pages from the storage mount_shm binds, as they are used.
// Each node's directory entry is embedded, and only a further hard link takes
// one of max_ram_link_entries. Without a page provider a writable
// regular file uses one of max_ram_file_buffers.
inline constexpr usize built_in_ram_nodes = 512;
inline constexpr usize max_ram_nodes = 4096;
inline constexpr usize max_ram_link_entries = 64;
inline constexpr usize max_ram_file_buffers = 48;
// Nodes the boot archive must leave for the running system: sockets, runtime
// directories, module mounts and boot-time files. A larger archive is refused
// at boot instead of starving userland later.
inline constexpr usize ram_runtime_reserve = 256;
// Maximum size of an optional RCU snapshot.
inline constexpr usize indexed_child_nodes = 64;
inline constexpr usize max_file_data = 4096;
inline constexpr usize positioned_bytes = 64 * 1024;

enum class NodeType : u8
{
    directory,
    regular,
    device,
    symlink,
    socket,
    fifo,
};

enum class FileSystemMode : u8
{
    ram_only,
    ext4_read_only,
    ext4_journaled,
    ext4_read_write,
};

inline constexpr u32 mode_type_mask = 0170000u;
inline constexpr u32 mode_socket = 0140000u;
inline constexpr u32 mode_symlink = 0120000u;
inline constexpr u32 mode_regular = 0100000u;
inline constexpr u32 mode_block_device = 0060000u;
inline constexpr u32 mode_directory = 0040000u;
inline constexpr u32 mode_character_device = 0020000u;
inline constexpr u32 mode_fifo = 0010000u;
inline constexpr u32 mode_permission_mask = 07777u;
inline constexpr u32 default_uid = 0;
inline constexpr u32 default_gid = 0;
inline constexpr u32 metadata_block_size = 512;
inline constexpr u32 access_execute = 1u;
inline constexpr u32 access_write = 2u;
inline constexpr u32 access_read = 4u;

[[nodiscard]] constexpr u32 node_type_mode(NodeType type)
{
    switch (type)
    {
        case NodeType::directory:
            return mode_directory;
        case NodeType::regular:
            return mode_regular;
        case NodeType::device:
            return mode_character_device;
        case NodeType::symlink:
            return mode_symlink;
        case NodeType::fifo:
            return mode_fifo;
        case NodeType::socket:
            return mode_socket;
    }
    return mode_regular;
}

[[nodiscard]] constexpr u32 mode_for(NodeType type, u32 permissions)
{
    return node_type_mode(type) | (permissions & mode_permission_mask);
}

[[nodiscard]] constexpr u64 blocks_for_size(usize size)
{
    return size / metadata_block_size + (size % metadata_block_size != 0);
}

struct Metadata
{
    NodeType type{NodeType::regular};
    MountTraits provider{};
    usize size{0};
    u32 mode{mode_for(NodeType::regular, 0644u)};
    u32 uid{default_uid};
    u32 gid{default_gid};
    u32 link_count{1};
    u32 block_size{metadata_block_size};
    u64 blocks{0};
    FileAttributes attributes{};
};

struct Credentials
{
    u32 uid{default_uid};
    u32 gid{default_gid};
    // The calling process's own list, which outlives the call; may be null.
    const user::GroupList* groups{};
};

// Final attributes of a new node, before publication.
struct InitialNodeAttributes
{
    NodeType type{NodeType::regular};
    u32 mode{0644u};
    u32 uid{default_uid};
    u32 gid{default_gid};
};

[[nodiscard]] inline bool has_access(const Metadata& metadata, Credentials credentials, u32 access)
{
    if ((access & ~(access_read | access_write | access_execute)) != 0)
    {
        return false;
    }
    if (access == 0)
    {
        return true;
    }
    if (credentials.uid == 0)
    {
        return true;
    }

    u32 shift = 0;
    if (credentials.uid == metadata.uid)
    {
        shift = 6;
    }
    else if (credentials.gid == metadata.gid || (credentials.groups && credentials.groups->contains(metadata.gid)))
    {
        shift = 3;
    }

    const auto permissions = (metadata.mode >> shift) & 07u;
    return (permissions & access) == access;
}

[[nodiscard]] Status require_access(const Metadata& metadata, Credentials credentials, u32 access);

struct FileBuffer
{
    std::array<std::byte, max_file_data> data{};
    usize size{0};
};

// One timestamp of a utimensat-style change: left alone, set to the current
// time, or set to an explicit epoch value.
struct TimestampChange
{
    enum class Kind : u8
    {
        omit,
        now,
        value
    };
    Kind kind{Kind::omit};
    i64 seconds{};
    u32 nanoseconds{};
};

// statfs facts of the filesystem holding a node, in blocks of block_size.
struct FilesystemStatistics
{
    u64 type{}, block_size{}, blocks{}, free_blocks{}, available_blocks{}, files{}, free_files{}, name_max{};
    bool read_only{};
};

struct DirectoryEntry
{
    FixedString<name_capacity> name{};
    Metadata metadata{};
};

struct DirectoryListing
{
    std::array<DirectoryEntry, directory_listing_capacity> entries{};
    usize count{0};
};

class VirtualFileSystem;
class FilePageCache;
class Node;
struct ResolveContext;
struct RenameCheck;

struct RemovalCheck
{
    const Node& victim;
    bool changed{};

    Status conflict()
    {
        changed = true;
        return {};
    }
};

// Direct calls and mounts through different VFS instances share this gate.
OK_KERNEL_STATE smp::SharedGate<smp::LockRank::ram_names> name_gate OK_KERNEL_STATE_INIT({});

class NameCommit final
{
public:
    NameCommit() = default;
    NameCommit(const NameCommit&) = delete;
    NameCommit& operator=(const NameCommit&) = delete;

    ~NameCommit()
    {
        if (shared_ && status)
        {
            name_gate.leave_shared();
        }
    }

private:
    const bool shared_ = !name_gate.owned_exclusive_by_current_cpu();

public:
    const Status status = shared_ ? name_gate.enter_shared() : Status::success();
};

// Internal topology checks must not be reported as directory access events.
enum class DirectoryReadIntent : u8
{
    access,
    inspection,
    dirents // RAM name, type and inode only
};

// Private destinations of one bounded executable read. Discard all on error.
using ImageBuffers = std::span<const std::span<std::byte>>;

// Providers with only read() return a page by value. Construct it directly
// in a leased slot even when the compiler inlines the fallback.
struct ProviderReadSlot
{
    std::atomic_flag busy{};
    alignas(Result<FileBuffer>) std::byte bytes[sizeof(Result<FileBuffer>)]{};
};

using ProviderReadPool = std::array<ProviderReadSlot, 8>;
OK_KERNEL_STATE ProviderReadPool provider_reads OK_KERNEL_STATE_INIT({});

class Node
{
    Result<usize> read_into(usize offset, std::span<std::byte> out) const
    {
        for (auto& slot : provider_reads)
        {
            if (slot.busy.test_and_set(std::memory_order_acquire))
            {
                continue;
            }
            auto* data = ::new (slot.bytes) Result<FileBuffer>(read(offset, out.size()));

            struct Lease
            {
                ProviderReadSlot& slot;
                Result<FileBuffer>* data;

                ~Lease()
                {
                    std::destroy_at(data);
                    slot.busy.clear(std::memory_order_release);
                }
            } lease{slot, data};

            if (!*data)
            {
                return data->status();
            }
            const auto& bytes = data->value();
            if (bytes.size > out.size() || bytes.size > bytes.data.size())
            {
                return Status::io_error("provider exceeded output capacity");
            }
            bulk::copy(out.data(), bytes.data.data(), bytes.size);
            return bytes.size;
        }
        return Status::no_memory("provider read pool exhausted");
    }

public:
    virtual ~Node() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual Metadata metadata() const = 0;
    virtual Result<FileBuffer> read(usize offset, usize count) const = 0;

    // One provider chunk into private kernel storage. Discard it on failure.
    virtual Result<usize> read_chunk(usize offset, std::span<std::byte> out) const
    {
        auto data = read(offset, out.size());
        if (!data)
        {
            return data.status();
        }
        const auto count = data.value().size < out.size() ? data.value().size : out.size();
        if (count > data.value().data.size())
        {
            return Status::io_error("provider exceeded file buffer capacity");
        }
        bulk::copy(out.data(), data.value().data.data(), count);
        return count;
    }

    virtual Result<usize> read_link(std::span<std::byte> out) const
    {
        return read_into(0, out);
    }

    virtual Status read_image(usize offset, ImageBuffers buffers) const
    {
        for (auto buffer : buffers)
        {
            while (!buffer.empty())
            {
                auto part = read_into(offset, buffer);
                if (!part)
                {
                    return part.status();
                }
                const auto count = part.value();
                if (!count || count > ~usize{} - offset)
                {
                    return Status::invalid_argument("truncated executable");
                }
                offset += count;
                buffer = buffer.subspan(count);
            }
        }
        return {};
    }

    virtual Status write(usize offset, std::span<const std::byte> data) = 0;

    // O_APPEND (spec 4.13): writes `data` at the end of the file as one step
    // and returns the offset written at. A provider overrides it to read the
    // size and write under one hold of its lock or operation gate, so that no
    // other description's write moves the end in between; this default
    // (size, then write) is atomic only while its caller holds the kernel lock.
    virtual Result<usize> append(std::span<const std::byte> data)
    {
        auto current = query_metadata();
        if (!current)
        {
            return current.status();
        }
        const auto offset = current.value().size;
        if (auto status = write(offset, data); !status)
        {
            return status;
        }
        return offset;
    }

    // Providers that can accept a prefix report it and the resolved start.
    virtual Result<usize> write_some(usize& offset, std::span<const std::byte> data, bool at_end)
    {
        if (at_end)
        {
            auto start = append(data);
            if (!start)
            {
                return start.status();
            }
            offset = start.value();
        }
        else if (auto status = write(offset, data); !status)
        {
            return status;
        }
        return data.size();
    }

    virtual Status truncate(usize)
    {
        return Status::unsupported("truncate unavailable");
    }

    virtual Status sync()
    {
        return Status::success();
    }

    // A stronger opt-in storage boundary. RAM and unqualified providers must
    // never turn an ordinary no-op sync into persistent-storage admission.
    virtual Status sync_persistent()
    {
        return Status::unsupported("node has no persistent synchronization contract");
    }

    virtual Status retain()
    {
        return Status::success();
    }

    // Release consumes one successful retain even if deferred cleanup fails.
    virtual Status release()
    {
        return Status::success();
    }

    virtual Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const
    {
        return Status::unsupported("directory listing unavailable");
    }

    // Start at zero and resume with next_directory_cookie after each entry.
    // A full page may be followed by more. The default slices list().
    virtual Result<DirectoryListing> list_from(
        usize start,
        DirectoryReadIntent intent = DirectoryReadIntent::access
    ) const
    {
        auto listing = list(intent);
        if (!listing || !start)
        {
            return listing;
        }
        auto& value = listing.value();
        const usize kept = start < value.count ? value.count - start : 0;
        for (usize i = 0; i < kept; ++i)
        {
            value.entries[i] = value.entries[start + i];
        }
        value.count = kept;
        return listing;
    }

    virtual Status remove(std::string_view, bool)
    {
        return Status::unsupported("remove unavailable");
    }

    // A conflict leaves the name untouched and asks the VFS to repeat its checks.
    virtual Status remove_checked(
        std::string_view name,
        bool directory,
        const ResolveContext&,
        RemovalCheck* check = nullptr
    )
    {
        return check ? Status::unsupported("conditional removal unavailable") : remove(name, directory);
    }

    // Sets the access and modification times and the change time to now.
    // Permission follows Linux utimensat and is the caller's to check.
    virtual Status set_times(TimestampChange, TimestampChange)
    {
        return Status::unsupported("timestamp changes unavailable");
    }

    // Linux's simple_statfs for a filesystem without storage of its own.
    virtual Result<FilesystemStatistics> filesystem_statistics() const
    {
        const auto data = query_metadata();
        if (!data)
        {
            return data.status();
        }
        FilesystemStatistics out{.block_size = 4096, .name_max = max_path_segment - 1};
        switch (data.value().provider.type)
        {
            case ProviderType::devfs:
                out.type = 0x01021994; // devtmpfs answers as tmpfs.
                return out;
            case ProviderType::proc:
                out.type = 0x9fa0;
                return out;
            case ProviderType::sysfs:
                out.type = 0x62656572;
                return out;
            default:
                return Status::unsupported("filesystem statistics unavailable");
        }
    }

    [[nodiscard]] virtual const void* filesystem_identity() const
    {
        return nullptr;
    }

    // A terminal device node (/dev/tty, /dev/console, /dev/ptmx, /dev/pts/N).
    // open() converts it through the scheduler, which re-validates the node.
    [[nodiscard]] virtual TerminalNode terminal_node() const
    {
        return {};
    }

    // A kernel control attribute (/sys). open() records it in the open file
    // description; writes to a cpu_online node go to the CPU hotplug service.
    [[nodiscard]] virtual ControlNode control_node() const
    {
        return {};
    }

    // A display, input or seat device node (/dev/displayN, /dev/input/eventN,
    // /dev/seat0); the native runtime routes its descriptors to seat0.
    [[nodiscard]] virtual DisplayNode display_node() const
    {
        return {};
    }

    // A native module's character device node (/dev/dri/card0); POSIX open
    // makes its description a module file (docs/modules/module-files.md).
    [[nodiscard]] virtual ModuleDevice module_device() const
    {
        return {};
    }

    // Only providers implementing the mapped-file I/O hooks expose a cache.
    // The provider retains exclusive control of its cache operations.
    [[nodiscard]] virtual FilePageCache* page_cache()
    {
        return nullptr;
    }

    // Legacy raw pointers carry no releasable lifetime token. Success promises
    // that this object's identity cannot be recycled for the owner's lifetime.
    // Recycling providers must record this exposure atomically while a lookup
    // retain or provider operation still excludes retirement. This callback
    // only records identity state; it must not perform device I/O.
    virtual Status expose_borrowed_identity()
    {
        return Status::unsupported("provider has no stable borrowed identity contract");
    }

    virtual Status link(std::string_view, Node&)
    {
        return Status::unsupported("hard links unavailable");
    }

    virtual Status link_checked(std::string_view name, Node& target, const ResolveContext&)
    {
        return link(name, target);
    }

    virtual Status rename(std::string_view, Node&, std::string_view)
    {
        return Status::unsupported("rename unavailable");
    }

    // False requests a fresh walk before any effect. Every name change
    // in a retrying provider must take NameCommit before provider locks.
    virtual Result<bool> rename_checked(std::string_view, Node&, std::string_view, const RenameCheck&)
    {
        return Status::unsupported("provider cannot verify rename");
    }

    // Path relative to a filesystem directory root, rebuilt from live entries.
    virtual Result<PathString> directory_path(const Node&) const
    {
        return Status::unsupported("directory path reconstruction unavailable");
    }

    // Directories expose their actual parent through lookup(".."); filesystem
    // roots return themselves. VFS handles mount crossing and confined roots.
    virtual Node* lookup(std::string_view child) = 0;
    virtual Status create(std::string_view name, NodeType type) = 0;

    // Success returns a stable, provider-owned borrowed node with final initial
    // attributes. Unsupported providers must reject before changing storage;
    // callers must not emulate this with post-publication chmod/chown.
    virtual Result<Node*> create_child(std::string_view, const InitialNodeAttributes&)
    {
        return Status::unsupported("initial child attributes are unavailable");
    }

    // Success transfers one retain with the final initial attributes. A provider
    // that recycles storage must override this creation-to-retain handoff.
    virtual Result<Node*> create_child_retained(std::string_view name, const InitialNodeAttributes& attributes)
    {
        auto created = create_child(name, attributes);
        if (!created)
        {
            return created.status();
        }
        if (!created.value())
        {
            return Status::io_error("creation provider returned no child");
        }
        if (auto status = created.value()->retain(); !status)
        {
            return status;
        }
        return created.value();
    }

    // Like create_child_retained, with the caller for a commit-time access check.
    virtual Result<Node*> create_child_checked(
        std::string_view name,
        const InitialNodeAttributes& attributes,
        const ResolveContext&
    )
    {
        return create_child_retained(name, attributes);
    }

    // Publish the target and ownership together; callers must not initialize an
    // already visible symlink through a later write/chown operation.
    virtual Status create_symlink(std::string_view, std::string_view, u32, u32)
    {
        return Status::unsupported("filesystem symlink creation is unavailable");
    }

    virtual Status create_symlink_checked(
        std::string_view name,
        std::string_view target,
        u32 uid,
        u32 gid,
        const ResolveContext&
    )
    {
        return create_symlink(name, target, uid, gid);
    }

    virtual Status chmod(u32 mode) = 0;

    // Public checked metadata mutation; unsupported providers refuse by default.
    virtual ModeChangeResult change_mode(u32, user::Credentials)
    {
        return ModeChangeResult::unavailable();
    }

    virtual ModeChangeResult change_owner(u32, u32, user::Credentials)
    {
        return ModeChangeResult::unavailable();
    }

    virtual Status chown(u32 uid, u32 gid) = 0;

    // Checked filesystem service operations. Infallible in-memory nodes may use
    // the defaults; I/O-backed nodes must override without discarding errors.
    [[nodiscard]] virtual Result<Metadata> query_metadata() const
    {
        return metadata();
    }

    virtual Result<Node*> lookup_child(std::string_view child)
    {
        auto* node = lookup(child);
        return node ? Result<Node*>{node} : Result<Node*>{Status::not_found("directory entry not found")};
    }

    // Success transfers one retain to the caller. Providers that can recycle
    // node storage concurrently must make lookup and retain one operation.
    virtual Result<Node*> lookup_child_retained(std::string_view child)
    {
        auto found = lookup_child(child);
        if (!found)
        {
            return found.status();
        }
        if (!found.value())
        {
            return Status::io_error("lookup provider returned no child");
        }
        if (auto status = found.value()->retain(); !status)
        {
            return status;
        }
        return found.value();
    }

    // True when read, write, sync and query_metadata serialize themselves
    // across CPUs (a filesystem operation gate), so a free syscall may call
    // them without the big kernel lock. Every other provider stays under it.
    [[nodiscard]] virtual bool concurrent_io() const
    {
        return false;
    }

    // A changing directory can resume by a stable key instead of an index.
    [[nodiscard]] virtual usize next_directory_cookie(usize current, const DirectoryEntry&) const
    {
        return current + 1;
    }

    // Positioned media I/O keeps offsets wide on ILP32. Buffer sizes stay native.
    virtual Result<u64> size64() const
    {
        auto current = query_metadata();
        return current ? Result<u64>{current.value().size} : Result<u64>{current.status()};
    }

    virtual Result<usize> read64(u64 offset, std::span<std::byte> out) const
    {
        if (offset > ~usize{} || out.size() > ~usize{} - offset)
        {
            return Status::overflow();
        }
        return read_chunk(static_cast<usize>(offset), out);
    }

    virtual Status write64(u64 offset, std::span<const std::byte> data)
    {
        if (offset > ~usize{} || data.size() > ~usize{} - offset)
        {
            return Status::overflow();
        }
        return write(static_cast<usize>(offset), data);
    }

    virtual Status truncate64(u64 size)
    {
        return size > ~usize{} ? Status::overflow() : truncate(static_cast<usize>(size));
    }

    [[nodiscard]] bool ram_node() const
    {
        return ram_;
    }

    // A provider can check the type and read in one admission.
    virtual Result<usize> read_positioned(usize offset, std::span<std::byte> out) const
    {
        auto info = query_metadata();
        if (!info)
        {
            return info.status();
        }
        if (info.value().type == NodeType::directory)
        {
            return Status::is_directory("directory cannot be read as a byte stream");
        }
        return out.empty() ? Result<usize>{usize{0}} : read_chunk(offset, out);
    }

    // A retained lookup's checked metadata can satisfy the same stat walk.
    [[nodiscard]] virtual bool reuse_lookup_metadata() const
    {
        return false;
    }

    // Opt in only when a provider accepts a whole staged range.
    [[nodiscard]] virtual bool positioned_range() const
    {
        return false;
    }

    // End is exclusive. Providers commit the entire range or refuse it.
    virtual Status allocate_range(usize, usize, u32)
    {
        return Status::unsupported("provider cannot reserve storage");
    }

    constexpr Node() = default;

private:
    friend class RamNode;
    friend class VirtualFileSystem;

    constexpr explicit Node(bool ram)
        : ram_(ram)
    {
    }

    bool ram_{}; // A RamNode. No provider can claim this for its own nodes.
};

struct PathHandle
{
    Node* node{nullptr};
    usize mount_id{0};
    bool operator==(const PathHandle&) const = default;
};

struct RamNameProbe;

struct ResolveContext
{
    PathHandle root{};
    PathHandle start{};
    Credentials credentials{};
    bool check_search{false};
    bool for_change{false};
    notify::Alias* alias{};
    const RamNameProbe* probe{};
    bool defer_alias{};
};

struct RenameCheck
{
    const Node& source;
    const Node* target; // Null means the destination must still be absent.
    const ResolveContext& from;
    const ResolveContext& to;
};

[[nodiscard]] inline Status entry_access(
    const ResolveContext& context,
    const Metadata& parent,
    const Metadata* victim = nullptr
)
{
    if (!parent.link_count)
    {
        return Status::not_found("parent directory was removed");
    }
    if (!context.check_search)
    {
        return {};
    }
    if (!has_access(parent, context.credentials, access_write | access_execute))
    {
        return Status::denied("filesystem permission denied");
    }
    const auto uid = context.credentials.uid;
    if (victim && (parent.mode & 01000u) && uid && uid != parent.uid && uid != victim->uid)
    {
        return Status::permission("sticky directory protects another owner's file");
    }
    return {};
}

enum class FinalComponent : u8
{
    follow,
    no_follow,
    parent,
    create_target,
    no_symlinks,
    create_directory,
    create_no_follow,
    // As `parent`, for calls that take the last name away.
    unlink_parent,
    rmdir_parent,
    rename_parent,
};

class PathReference final
{
public:
    static Result<PathReference> retain(PathHandle handle)
    {
        if (!handle.node)
        {
            return Status::denied("descriptor has no executable node");
        }
        if (auto status = handle.node->retain(); !status)
        {
            return status;
        }
        return PathReference{handle};
    }

    ~PathReference()
    {
        static_cast<void>(release());
    }

    // Consume this reference even when filesystem cleanup fails. Successful
    // service boundaries call this explicitly before publishing their result.
    [[nodiscard]] Status release()
    {
        auto* node = handle_.node;
        handle_ = {};
        return node ? node->release() : Status::success();
    }

    [[nodiscard]] Node* take_node()
    {
        return std::exchange(handle_, PathHandle{}).node;
    }

    PathReference(const PathReference&) = delete;
    PathReference& operator=(const PathReference&) = delete;

    PathReference(PathReference&& other) noexcept
        : handle_(other.handle_)
    {
        other.handle_ = {};
    }

    [[nodiscard]] PathHandle handle() const
    {
        return handle_;
    }

    [[nodiscard]] Node* node() const
    {
        return handle_.node;
    }

private:
    friend class VirtualFileSystem;

    explicit PathReference(PathHandle handle)
        : handle_(handle)
    {
    }

    PathHandle handle_{};
};

// Owns a RAM socket inode and its namespace attachment. The VFS must outlive
// every token; a retained node alone does not keep a mount attached.
class SocketPathReference final
{
public:
    ~SocketPathReference();
    SocketPathReference(const SocketPathReference&) = delete;
    SocketPathReference& operator=(const SocketPathReference&) = delete;
    SocketPathReference& operator=(SocketPathReference&&) = delete;

    SocketPathReference(SocketPathReference&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr))
        , handle_(std::exchange(other.handle_, PathHandle{}))
    {
    }

    [[nodiscard]] Node* get() const
    {
        return handle_.node;
    }

    [[nodiscard]] PathHandle handle() const
    {
        return handle_;
    }

    [[nodiscard]] bool valid() const
    {
        return owner_ && handle_.node;
    }

    [[nodiscard]] bool same_identity(const SocketPathReference& other) const
    {
        return valid() && other.valid() && owner_ == other.owner_ && handle_ == other.handle_;
    }

    [[nodiscard]] Status release();

private:
    friend class VirtualFileSystem;

    SocketPathReference(VirtualFileSystem& owner, PathHandle handle)
        : owner_(&owner)
        , handle_(handle)
    {
    }

    VirtualFileSystem* owner_{};
    PathHandle handle_{};
};

// A namespace attachment identity, without ownership of provider storage.
class VfsMountHandle final
{
public:
    VfsMountHandle() = default;

    [[nodiscard]] bool valid() const
    {
        return owner_ && id_;
    }

    [[nodiscard]] usize id() const
    {
        return id_;
    }

private:
    friend class VirtualFileSystem;

    VfsMountHandle(const VirtualFileSystem& owner, usize id)
        : owner_(&owner)
        , id_(id)
    {
    }

    const VirtualFileSystem* owner_{};
    usize id_{};
};

enum class OwnedMountKind : u8
{
    provider,
    ram
};

struct OwnedMountExpectation
{
    VfsMountHandle attachment{};
    std::string_view path{};
    OwnedMountKind kind{OwnedMountKind::provider};
    // The default handle names the underlying RAM namespace.
    VfsMountHandle covered_mount{};
};

struct RamDirectoryIndex;

class RamNode final : public Node
{
public:
    constexpr RamNode()
        : Node(true)
    {
    }

    Status configure(std::string_view name, NodeType type, FileBuffer* data);
    Status configure_readonly(std::string_view name, std::span<const std::byte> data, u32 mode);
    Status attach_child(RamNode& child, std::string_view name = {}, const ResolveContext& context = {});
    // Detaching and moving are told which nodes their caller found under the
    // names and checked. False: a name has another node now, nothing changed,
    // and the caller checks again.
    Result<bool> detach_child(std::string_view name, const Node& expected, const ResolveContext& context = {});
    // `target` is null when the caller found nothing under the new name.
    Result<bool> move_child(
        std::string_view old_name,
        const Node& expected,
        RamNode& new_parent,
        std::string_view new_name,
        const Node* target,
        const ResolveContext& from = {},
        const ResolveContext& to = {}
    );

    [[nodiscard]] std::string_view name() const override
    {
        return name_.view();
    }

    [[nodiscard]] Metadata metadata() const override;
    Result<FileBuffer> read(usize offset, usize count) const override;
    Result<usize> read_chunk(usize offset, std::span<std::byte> out) const override;

    [[nodiscard]] bool positioned_range() const override
    {
        return static_cast<bool>(backing_);
    }

    Result<usize> read_positioned(usize offset, std::span<std::byte> out) const override
    {
        return out.empty() ? Node::read_positioned(offset, out) : read_chunk(offset, out);
    }

    Result<usize> read_link(std::span<std::byte> out) const override;
    Status read_image(usize offset, ImageBuffers buffers) const override;
    Result<usize> write_some(usize& offset, std::span<const std::byte> data, bool at_end) override;
    Status write(usize offset, std::span<const std::byte> data) override;
    Result<usize> append(std::span<const std::byte> data) override;
    Status truncate(usize size) override;
    Status allocate_to(usize end, bool keep, usize clear_from = ~usize{0});

    // Data and metadata change under the node's own lock (WP7a: RAM file
    // I/O runs without the kernel lock).
    [[nodiscard]] bool concurrent_io() const override
    {
        return true;
    }

    Status retain() override;
    Status release() override;
    Status expose_borrowed_identity() override;

    const void* filesystem_identity() const override
    {
        return owner_;
    }

    Status link(std::string_view name, Node& target) override;
    Status link_checked(std::string_view name, Node& target, const ResolveContext& context) override;
    Status rename(std::string_view old_name, Node& new_parent, std::string_view new_name) override;
    Result<bool> rename_checked(
        std::string_view old_name,
        Node& new_parent,
        std::string_view new_name,
        const RenameCheck& check
    ) override;
    Result<PathString> directory_path(const Node& root) const override;
    Node* lookup(std::string_view child) override;
    Result<Node*> lookup_child_retained(std::string_view child) override;
    Status create(std::string_view name, NodeType type) override;
    Status chmod(u32 mode) override;
    ModeChangeResult change_mode(u32 mode, user::Credentials caller) override;
    ModeChangeResult change_owner(u32 uid, u32 gid, user::Credentials caller) override;
    Status chown(u32 uid, u32 gid) override;
    // Reading leaves the access time alone; only creation and this set it.
    Status set_times(TimestampChange access, TimestampChange modification) override;
    [[nodiscard]] Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;
    [[nodiscard]] Result<DirectoryListing> list_from(
        usize start,
        DirectoryReadIntent = DirectoryReadIntent::access
    ) const override;
    [[nodiscard]] Result<FilesystemStatistics> filesystem_statistics() const override;

    // The original name and inode number are immutable across a retain.
    void complete_alias(notify::Alias& alias) const
    {
        alias.self = {owner_, metadata_.attributes.inode};
        static_cast<void>(alias.name.assign(name()));
    }

    [[nodiscard]] FileBuffer* writable_storage() const
    {
        return data_;
    }

    [[nodiscard]] bool used() const
    {
        return used_;
    }

    [[nodiscard]] NodeType type() const
    {
        return metadata_.type;
    }

private:
    friend class VirtualFileSystem;
    friend struct RamDirectoryIndex;
    friend struct RamNameProbe;
    Status retain_locked();
    [[nodiscard]] bool reusable() const;
    // Gives up a node whose creation failed before it had a name.
    void discard();
    Status configure_locked(std::string_view name, NodeType type, FileBuffer* data);
    Status write_locked(usize offset, std::span<const std::byte> data);
    [[nodiscard]] EpochTimestamp now() const;
    // Under lock_: a change of the contents (or entries), or of the inode only.
    void changed_locked(bool contents);
    // After a write or truncation in the store, begun at `times`: times that
    // were set explicitly since then are later ones and stay.
    [[nodiscard]] user::native::SharedFileHandle backing(u32& times) const;
    void stored(u32 times);
    template <typename Operation>
    Result<Node*> with_child_identity(
        std::string_view child,
        Operation&& operation,
        const ResolveContext* search = nullptr,
        notify::Key* parent = nullptr,
        RamNameProbe* probe = nullptr
    );
    template <bool Changing>
    Result<Node*> lookup_retained(
        std::string_view child,
        bool final = true,
        NodeType* type = nullptr,
        const ResolveContext* search = nullptr,
        notify::Key* parent = nullptr,
        RamNameProbe* probe = nullptr
    );

    // One name in a directory, on the directory's list in creation order.
    // `node` is null exactly while the entry is free. Entries change under
    // ram_topology and the directory's lock; configuring a node leaves its own
    // entry alone, so a read-only replacement keeps its place.
    struct Child
    {
        FixedString<max_path_segment> name{};
        RamNode* node{nullptr};
        Child* next{};
        Child* previous{};
        Child* collision{};
        RamNode* directory{};

        std::string_view label() const
        {
            return name.empty() ? node->name() : name.view();
        }
    };

    [[nodiscard]] Child*& bucket(std::string_view name) const;
    void index_child(Child& entry);
    void unindex_child(Child& entry);
    [[nodiscard]] Child* child_entry(std::string_view name, const RamNameProbe* probe = nullptr) const;
    [[nodiscard]] Node* find_child(std::string_view child, RamNameProbe* probe);
    // A free entry for a new name of `child`: its embedded one, or for a
    // further hard link one of the VFS's pool. Null when that is exhausted.
    [[nodiscard]] Child* free_entry(RamNode& child);
    void append_child(Child& entry, std::string_view name, RamNode& child);
    void unlink_child(Child& entry);
    VirtualFileSystem* owner_{nullptr};
    RamNode* parent_{nullptr};
    u32 references_{0};
    std::atomic<u32> times_set_{}; // Counts set_times.
    u16 pool_index_{};
    bool used_{false};
    bool borrowed_identity_exposed_{false};
    FixedString<max_path_segment> name_{};
    Metadata metadata_{};
    FileBuffer* data_{nullptr};

    // Before a page provider is bound, each built-in inode contributes
    // storage to the standalone tree. A long target owns several chunks.
    struct LinkChunk
    {
        std::atomic_flag busy{};
        LinkChunk* next{};
        std::array<std::byte, 512> bytes{};
    };

    LinkChunk* link_{};
    Status store_link(std::string_view target);
    void* take_link_locked();
    usize copy_link_locked(usize offset, std::span<std::byte> out) const;
    user::native::SharedFileHandle backing_{};
    [[nodiscard]] user::native::SharedFileHandle backing() const;
    user::native::SharedFileHandle take_backing_locked(void*& link_page);
    std::span<const std::byte> readonly_data_{};
    bool readonly_{false};
    Child entry_{};
    Child* first_child_{nullptr};
    Child* last_child_{nullptr};
    usize child_count_{0};
    u64 revision_{};
    mutable Child* cursor_{};
    mutable usize cursor_offset_{};
    mutable smp::SpinLock lock_{};
    static constexpr u8 initial_index_threshold = 8;
    u8 index_hits_{};
    u8 index_threshold_{initial_index_threshold};
    std::atomic<RamDirectoryIndex*> index_{};
};

class VirtualFileSystem final
{
public:
    VirtualFileSystem();

    // RAM nodes made or changed from now on carry this clock's time.
    void set_ram_clock(EpochClock clock)
    {
        ram_clock_.store(clock, std::memory_order_release);
    }

    ~VirtualFileSystem();
    VirtualFileSystem(const VirtualFileSystem&) = delete;
    VirtualFileSystem& operator=(const VirtualFileSystem&) = delete;
    VirtualFileSystem(VirtualFileSystem&&) = delete;
    VirtualFileSystem& operator=(VirtualFileSystem&&) = delete;

    void set_mode(FileSystemMode mode)
    {
        smp::ScopedSpinLock guard(lock_);
        mode_ = mode;
    }

    [[nodiscard]] FileSystemMode mode() const
    {
        smp::ScopedSpinLock guard(lock_);
        return mode_;
    }

    // Borrowed compatibility requires the provider to outlive this VFS.
    Status mount_borrowed(std::string_view path, Node& root);

    Status mount(std::string_view path, Node& root)
    {
        return mount_borrowed(path, root);
    }

    Result<VfsMountHandle> mount_owned(std::string_view path, MountedRootReference root);
    // Publish an empty RAM directory from this VFS's pool over an existing
    // directory. All admission and initial attributes precede publication.
    Result<VfsMountHandle> mount_ram_owned(
        std::string_view path,
        u32 mode = 0755u,
        u32 uid = default_uid,
        u32 gid = default_gid
    );
    // Also binds the storage every RAM filesystem of this VFS uses from now on.
    Status mount_shm(user::native::ShmStorage storage = {});
    // Shutdown: gives back what the RAM files hold, once nothing has them open.
    Status retire_ram_contents();

    // The pages of the storage that hold nodes; they stay until the VFS ends.
    [[nodiscard]] usize ram_node_pages() const
    {
        smp::ScopedSpinLock pool(ram_pool_);
        return (node_count_ - built_in_ram_nodes + nodes_per_page - 1) / nodes_per_page;
    }

    // The caller retains the node through use of the handle.
    [[nodiscard]] user::native::SharedFileHandle shm_file(Node* node)
    {
        const auto* ram = ram_node(node);
        return ram ? ram->backing_ : user::native::SharedFileHandle{};
    }

    // The loader only keeps spans inside the linked, immutable boot archive.
    [[nodiscard]] std::span<const std::byte> archive_bytes(Node* node, std::span<const std::byte> archive)
    {
        const auto* ram = ram_node(node);
        if (!ram || archive.empty())
        {
            return {};
        }
        const smp::ScopedSpinLock guard(ram->lock_);
        const auto bytes = ram->readonly_data_;
        const uptr offset = reinterpret_cast<uptr>(bytes.data()) - reinterpret_cast<uptr>(archive.data());
        if (!ram->readonly_ || ram->metadata_.type != NodeType::regular || offset > archive.size()
            || bytes.size() > archive.size() - offset)
        {
            return {};
        }
        return bytes;
    }

    Status allocate_ram(Node* node, usize end, bool keep, usize clear_from = ~usize{0})
    {
        auto* ram = ram_node(node);
        return ram ? ram->allocate_to(end, keep, clear_from) : Status::unsupported("provider cannot reserve storage");
    }

    [[nodiscard]] bool shm_mounted() const
    {
        return shm_mount_.valid();
    }

    Status detach_shm();
    // Check the exact attached owner inventory without callbacks or effects.
    // This snapshot grants no admission barrier, owner drain or seal proof;
    // callers must recheck after closing producers and before consuming mounts.
    [[nodiscard]] Status preflight_owned_mounts(std::span<const OwnedMountExpectation> expected) const;
    // Copy one of nine fixed inventory rows without provider callbacks. Slot 0
    // is the underlying RAM namespace; rows 1 through 8 include tombstones.
    // Rejection leaves output unchanged. Observation grants no lifetime or seal.
    [[nodiscard]] Status mount_snapshot(u32 slot, MountSnapshot& output) const;
    // After the producer barrier and scheduler drain: RAM references must be
    // exactly the VFS's own mount holds, including detached namespace history.
    // Provider reference ownership is checked by its original clean seal.
    [[nodiscard]] Status shutdown_reference_status() const;
    Status detach(VfsMountHandle mount);
    Result<PathReference> resolve(
        const ResolveContext& context,
        std::string_view path,
        FinalComponent policy = FinalComponent::follow,
        ModuleDevice* device = nullptr
    );
    Status create(
        const ResolveContext& context,
        std::string_view path,
        NodeType type,
        u32 mode,
        u32 uid,
        u32 gid,
        std::string_view target = {},
        bool follow_final = false
    );
    Result<PathReference> create_file(
        const ResolveContext& context,
        std::string_view path,
        u32 mode,
        u32 uid,
        u32 gid,
        bool follow_final,
        bool* created = nullptr,
        ModuleDevice* device = nullptr
    );
    Result<SocketPathReference> create_socket(const ResolveContext& context, std::string_view path, u32 mode);
    // Traversal checks and final socket write permission use one captured ID pair.
    Result<SocketPathReference> resolve_socket(const ResolveContext& context, std::string_view path);

    [[nodiscard]] usize socket_path_reference_count() const
    {
        smp::ScopedSpinLock guard(lock_);
        return socket_path_references_;
    }

    [[nodiscard]] usize ram_mount_count() const
    {
        smp::ScopedSpinLock guard(lock_);
        return ram_mounts_;
    }

    [[nodiscard]] usize ram_detach_count() const
    {
        smp::ScopedSpinLock guard(lock_);
        return ram_detaches_;
    }

    Status link(
        const ResolveContext& source_context,
        std::string_view source,
        const ResolveContext& target_context,
        std::string_view target,
        FinalComponent policy = FinalComponent::no_follow
    );
    // With no_replace an existing target is refused, and one another CPU
    // creates meanwhile is never replaced either.
    Status rename(
        const ResolveContext& source_context,
        std::string_view source,
        const ResolveContext& target_context,
        std::string_view target,
        bool no_replace = false
    );
    Status remove(const ResolveContext& context, std::string_view path, bool directory);
    Status create(std::string_view path, NodeType type);
    // Exact root-owned boot metadata, before publication. Existing directories
    // must already match; mounted providers and symlink traversal are refused.
    Status import_archive_directory(std::string_view path, u32 mode);
    Status create_readonly_file(
        std::string_view path,
        std::span<const std::byte> data,
        u32 mode = 0555u,
        bool replace = false
    );
    Status link(std::string_view oldpath, std::string_view newpath);
    Status rename(std::string_view oldpath, std::string_view newpath);
    Status unlink(std::string_view path);
    Status rmdir(std::string_view path);
    Status chmod(std::string_view path, u32 mode);
    Status chown(std::string_view path, u32 uid, u32 gid);
    Status write_file(std::string_view path, std::span<const std::byte> data);
    Result<FileBuffer> read_file(std::string_view path);
    Result<DirectoryListing> list(std::string_view path);
    Result<Metadata> stat(std::string_view path);
    Result<Metadata> stat_at(
        const ResolveContext& context,
        std::string_view path,
        FinalComponent policy,
        usize* mount_id = nullptr
    );
    // Caller retains node identity through this checked snapshot.
    Result<Metadata> query_metadata(Node& node) const;
    [[nodiscard]] Node* lookup(std::string_view path, usize* mount_id = nullptr);
    // Zero is the underlying RAM namespace; mounted roots have stable nonzero IDs.
    // Automatic selection is for inspection only. Directory handles retain an ID.
    static constexpr usize automatic_mount_id = ~usize{0};
    Result<PathString> directory_path(Node& directory, usize mount_id = automatic_mount_id);
    // Its parent and entry name, for the watches on the parent. A mount root,
    // a removed directory and a system without watches leave the alias alone.
    void name_directory(PathHandle directory, notify::Alias& alias);
    // The scheduler's terminal namespace, attached once before the device
    // filesystem is (DeviceFileSystem::attach_terminals); the same object again
    // succeeds, another one is busy.
    Status attach_terminal_namespace(TerminalNamespace& terminals);
    [[nodiscard]] TerminalNamespace* terminal_namespace() const;
    // The device number of a registered (mounted) filesystem identity.
    [[nodiscard]] Result<FilesystemDevice> filesystem_device(const void* identity) const;

    // A certificate proves only that admission failed before provider effects.
    // Moving transfers the one enqueue attempt; it never grants an operation.
    class OperationContention final
    {
    public:
        OperationContention() = default;
        OperationContention(const OperationContention&) = delete;
        OperationContention& operator=(const OperationContention&) = delete;

        OperationContention(OperationContention&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , serial_(std::exchange(other.serial_, 0))
        {
        }

        OperationContention& operator=(OperationContention&&) = delete;

        [[nodiscard]] bool valid() const
        {
            return owner_ && serial_;
        }

    private:
        friend class VirtualFileSystem;

        OperationContention(const VirtualFileSystem& owner, u64 serial)
            : owner_(&owner)
            , serial_(serial)
        {
        }

        const VirtualFileSystem* owner_{};
        u64 serial_{};
    };

    struct MetadataAdmission
    {
        Result<Metadata> result;
        OperationContention contention;

        explicit MetadataAdmission(Result<Metadata> value)
            : result(std::move(value))
        {
        }

        MetadataAdmission(Result<Metadata> value, OperationContention pending)
            : result(std::move(value))
            , contention(std::move(pending))
        {
        }
    };

    // One read-only request spans resolve/query/checked release. No ambient
    // permit lets a provider's reentrant call borrow this operation.
    [[nodiscard]] MetadataAdmission try_stat_absolute(
        std::string_view path,
        Credentials credentials,
        FinalComponent policy = FinalComponent::follow
    );
    [[nodiscard]] Result<bool> queue_certified_operation_wait(
        OperationContention&& contention,
        sched::WaitTicket ticket,
        const void* consumer
    );
    [[nodiscard]] Result<sched::WaitTicket> take_ready_certified_operation_wait(const void* consumer);
    [[nodiscard]] Status cancel_certified_operation_wait(sched::WaitTicket ticket, const void* consumer);

    // Optional restart adapter: arm the scheduler's exact wait first, enqueue,
    // and complete immediately when false is returned. Drain ready tokens via
    // SchedulerState::complete_wait after dropping every VFS memory lock.
    // This notification queue does not park a kernel stack or restart a syscall.
    static constexpr usize operation_wait_capacity = 16;
    [[nodiscard]] Result<bool> queue_operation_wait(sched::WaitTicket ticket);
    [[nodiscard]] Result<sched::WaitTicket> take_ready_operation_wait();
    [[nodiscard]] Status cancel_operation_wait(sched::WaitTicket ticket);

private:
    friend class SocketPathReference;
    friend class RamNode;
    // One namespace operation spans callbacks, but its admission memory lock
    // never does. Synchronous contention returns busy, including reentrancy.
    // Operations hold the vfs_namespace gate shared, so several CPUs walk and
    // change the namespace at once (RAM topology under ram_topology, each
    // provider under its own gate); mount, detach and the boot imports hold
    // it exclusive (spec 4.13). Admission never waits for the gate.
    enum class OperationMode : u8
    {
        shared,
        exclusive
    };

    class OperationGuard final
    {
    public:
        explicit OperationGuard(
            const VirtualFileSystem& owner,
            OperationContention* contention = nullptr,
            OperationMode mode = OperationMode::shared
        )
            : owner_(owner)
            , admission_(owner.enter_operation(contention, mode))
        {
        }

        OperationGuard(const OperationGuard&) = delete;
        OperationGuard& operator=(const OperationGuard&) = delete;

        ~OperationGuard()
        {
            if (admission_)
            {
                owner_.leave_operation(admission_.value());
            }
        }

        [[nodiscard]] explicit operator bool() const
        {
            return bool(admission_);
        }

        [[nodiscard]] Status status() const
        {
            return admission_.status();
        }

    private:
        const VirtualFileSystem& owner_;
        Result<u64> admission_;
    };

    [[nodiscard]] Result<u64> enter_operation(
        OperationContention* contention = nullptr,
        OperationMode mode = OperationMode::shared
    ) const;
    void leave_operation(u64 serial) const;

    // Some CPU holds the namespace gate, shared or exclusive.
    [[nodiscard]] bool operation_active() const
    {
        return namespace_.exclusive_held() || namespace_.shared_holders() != 0;
    }
    enum class OperationWaitPhase : u8
    {
        unused,
        waiting,
        ready
    };

    struct OperationWait
    {
        sched::WaitTicket ticket{};
        OperationWaitPhase phase{OperationWaitPhase::unused};
        const void* consumer{};
    };

    struct Resolution
    {
        PathHandle object{};
        std::string_view leaf{};
        FixedString<name_capacity> expanded_leaf{};

        std::string_view component() const
        {
            return leaf.empty() ? expanded_leaf.view() : leaf;
        }

        bool trailing_slash{false};
        std::optional<PathReference> retained{};
    };

    [[nodiscard]] bool mount_point_busy(std::string_view path, PathHandle target) const;
    Result<VfsMountHandle> mount_ram_unlocked(std::string_view path, u32 mode, u32 uid, u32 gid);
    Result<PathReference> create_unlocked(
        const ResolveContext& context,
        std::string_view path,
        NodeType type,
        u32 mode,
        u32 uid,
        u32 gid,
        std::string_view target,
        bool follow_final,
        bool socket_reference = false,
        bool* created = nullptr,
        ModuleDevice* device = nullptr
    );
    // One attempt, from path resolution on. `changed`: another CPU changed a
    // name between its checks and the commit, so nothing was done.
    Status rename_unlocked(
        const ResolveContext& source_context,
        std::string_view oldpath,
        const ResolveContext& target_context,
        std::string_view newpath,
        bool no_replace,
        bool& changed
    );
    Status remove_unlocked(const ResolveContext& context, std::string_view path, bool directory, bool& changed);
    [[nodiscard]] Status admit_socket_reference(PathHandle handle) const;
    void add_socket_reference(PathHandle handle);
    [[nodiscard]] Status release_socket_reference(PathHandle handle);
    [[nodiscard]] Status retire_ram_tree(RamNode& root);
    Result<Metadata> stat_unlocked(
        const ResolveContext& context,
        std::string_view path,
        FinalComponent policy,
        usize* mount_id = nullptr
    );
    void complete_metadata(const Node& node, Metadata& metadata) const;
    [[nodiscard]] Status validate_mount_id(usize mount_id) const;
    [[nodiscard]] PathHandle root_handle() const;
    [[nodiscard]] Result<PathReference> parent_reference(PathHandle directory, PathHandle root);
    void name_directory_unlocked(PathHandle directory, notify::Alias& alias);
    [[nodiscard]] Result<Node*> lookup_for_change(Node* parent, std::string_view name, RamNameProbe& probe);
    [[nodiscard]] Result<Resolution> resolve_unlocked(
        const ResolveContext& context,
        std::string_view path,
        FinalComponent policy,
        ModuleDevice* device = nullptr,
        std::optional<Metadata>* snapshot = nullptr,
        RamNameProbe* probe = nullptr
    );
    [[nodiscard]] Status parent_access(const ResolveContext& context, PathHandle parent, Node* victim = nullptr);
    [[nodiscard]] Result<bool> protects_mount(Node& node);
    [[nodiscard]] Node* lookup_unlocked(std::string_view path, usize* mount_id = nullptr);
    [[nodiscard]] RamNode* allocate_node(
        std::string_view name,
        NodeType type,
        bool readonly = false,
        const InitialNodeAttributes* initial = nullptr
    );
    [[nodiscard]] RamNode* take_node_locked(
        std::string_view name,
        NodeType type,
        bool readonly,
        usize& seen,
        const InitialNodeAttributes* initial
    );
    bool grow_nodes(usize seen);
    Status release_contents();
    [[nodiscard]] FilesystemStatistics ram_statistics() const;

    [[nodiscard]] RamNode& pooled_node(usize index) const
    {
        return index < built_in_ram_nodes ? const_cast<RamNode&>(nodes_[index])
                                          : node_pages_[(index - built_in_ram_nodes) / nodes_per_page]
                                                       [(index - built_in_ram_nodes) % nodes_per_page];
    }

    [[nodiscard]] FileBuffer* allocate_file_buffer(NodeType type);
    void release_file_buffer(FileBuffer* buffer);
    [[nodiscard]] Node* parent_for(std::string_view path, FixedString<name_capacity>& leaf, usize* mount_id = nullptr);
    [[nodiscard]] static bool next_segment(std::string_view path, usize& cursor, std::string_view& segment);

    [[nodiscard]] RamNode* ram_node(Node* node);
    enum class MountPhase : u8
    {
        unused,
        borrowed,
        owned,
        owned_ram,
        detached
    };

    struct Mount
    {
        [[nodiscard]] bool attached() const
        {
            return phase == MountPhase::borrowed || phase == MountPhase::owned || phase == MountPhase::owned_ram;
        }

        MountPhase phase{MountPhase::unused};
        MountTraits provider{};
        FixedString<path_capacity> path{};
        Node* root{nullptr};
        Node* covered{nullptr};
        usize covered_mount_id{0};
        std::optional<PathReference> covered_reference{};
        std::optional<MountedRootReference> root_reference{};
        std::optional<PathReference> ram_root_reference{};
        usize socket_references{};
    };

    void set_mount_phase(Mount& entry, MountPhase phase);

    FilesystemIdentities<9> identities_{};
    TerminalNamespace* terminals_{};
    IdentitySequence<> inode_sequence_{};
    FileSystemMode mode_{FileSystemMode::ram_only};
    std::array<RamNode, built_in_ram_nodes> nodes_{};
    static constexpr usize nodes_per_page = 4096 / sizeof(RamNode);
    // Under ram_pool_: pages are added and stay, so that a node of a page once
    // seen may be read under its own lock.
    std::array<RamNode*, (max_ram_nodes - built_in_ram_nodes + nodes_per_page - 1) / nodes_per_page> node_pages_{};
    usize node_count_{built_in_ram_nodes}; // Under ram_pool_.
    std::array<RamNode::Child*, max_ram_nodes> names_{};
    std::array<RamNode::Child, max_ram_link_entries> link_entries_{}; // under ram_topology_
    std::array<RamNode::LinkChunk, built_in_ram_nodes> link_chunks_{};
    std::array<FileBuffer, max_ram_file_buffers> file_buffers_{};
    std::array<bool, max_ram_file_buffers> file_buffer_used_{};
    RamNode* root_{nullptr};
    usize socket_path_references_{}, ram_mounts_{}, ram_detaches_{};
    mutable u64 operation_serial_{};
    // The vfs_namespace gate: mounts_ and mount crossing (spec 2, rank 14).
    mutable smp::SharedGate<smp::LockRank::vfs_namespace> namespace_{};
    // The RAM filesystems' topology (RamNode parent_ and entry lists;
    // create, unlink, rename and link) and locked lookup fallback.
    // One lock for every RAM tree of this VFS.
    mutable smp::RankedSpinLock<smp::LockRank::ram_topology> ram_topology_{};
    std::atomic<EpochClock> ram_clock_{};
    // The RAM node and file-buffer pools (an unranked leaf).
    mutable smp::SpinLock ram_pool_{};
    Status mount_cleanup_failure_{};
    mutable std::array<OperationWait, operation_wait_capacity> operation_waits_{};
    mutable u32 waiting_{};
    mutable smp::SpinLock lock_{};
    // Mount fallbacks run while RAM nodes, provider-facing locks and admission
    // bookkeeping still exist. External provider storage must outlive the VFS.
    std::array<Mount, 8> mounts_{};
    u32 attached_{};
    usize root_mount_id_{};
    VfsMountHandle shm_mount_{};
    user::native::ShmStorage storage_{};
};

} // namespace ok::fs
