#include "../fs/inotify.hpp"
#include "../ipc/mqueue.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/net/native_tcp_stream.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/posix/posix.hpp"
#include "ok/user/native_shared_files.hpp"

namespace ok::window
{
// Hosted POSIX models can omit the window node.
bool reserved_open(u32 pid, u32 uid) __attribute__((weak));
} // namespace ok::window

namespace ok::posix
{
namespace
{

// Retained nodes are canonical across opens and hard links. Collisions only
// serialize unrelated writers, without allocating on the write path.
constinit std::array<smp::ServingGate<file_write_rank>, 127> file_writers{};

auto& writer_gate(const sched::OpenFileDescription& entry)
{
    const uptr key = entry.native_shared_file ? entry.native_shared_file.slot : reinterpret_cast<uptr>(entry.node);
    return file_writers[key % file_writers.size()];
}

// The serialized caller pins a description before any creation/truncation.
// Publication transfers its lifetime to a descriptor; every failure drops it.
class PendingDescription final : private NonCopyable
{
public:
    PendingDescription(sched::SchedulerState& owner, u16 id)
        : owner_(&owner)
        , id_(id)
    {
    }

    ~PendingDescription()
    {
        if (owner_)
        {
            static_cast<void>(owner_->release_description(id_));
        }
    }

    u16 take()
    {
        owner_ = nullptr;
        return id_;
    }

    Status publish(
        sched::ProcessResources& resources,
        sched::SchedulerState::DescriptorSlot& slot,
        bool close_on_exec,
        const sched::SchedulerState::FileOpen* opening
    )
    {
        auto status = owner_->install_reserved_descriptor(
            resources,
            slot,
            id_,
            close_on_exec,
            sched::SchedulerState::DescriptorReference::transfer,
            opening
        );
        if (status)
        {
            take();
        }
        return status;
    }

private:
    sched::SchedulerState* owner_;
    u16 id_;
};

// A descriptor slot reserved under the files lock before the work that
// fills it (spec 4.13): a concurrent open of a sibling thread takes another
// slot; a failure gives it back.
class ReservedSlot final : private NonCopyable
{
public:
    ReservedSlot(sched::SchedulerState& owner, sched::ProcessResources& resources)
        : owner_(owner)
        , resources_(resources)
    {
    }

    ~ReservedSlot()
    {
        owner_.cancel_descriptor_slot(resources_, slot_);
    }

    [[nodiscard]] Result<u16> reserve_open(bool window_service)
    {
        return owner_.reserve_open(resources_, slot_, window_service);
    }

    [[nodiscard]] Status reserve(Fd minimum = 0)
    {
        auto reserved = owner_.reserve_descriptor_slot(resources_, minimum);
        if (!reserved)
        {
            return reserved.status();
        }
        slot_ = reserved.value();
        return {};
    }

    sched::SchedulerState::DescriptorSlot take()
    {
        return std::exchange(slot_, {});
    }

    [[nodiscard]] Fd fd() const
    {
        return slot_.fd;
    }

    [[nodiscard]] Status publish(
        PendingDescription& pending,
        bool close_on_exec,
        const sched::SchedulerState::FileOpen* opening = nullptr
    )
    {
        return pending.publish(resources_, slot_, close_on_exec, opening);
    }

    [[nodiscard]] Status publish(u16 description, bool close_on_exec)
    {
        return owner_.install_reserved_descriptor(resources_, slot_, description, close_on_exec);
    }

private:
    sched::SchedulerState& owner_;
    sched::ProcessResources& resources_;
    sched::SchedulerState::DescriptorSlot slot_{};
};

bool is_readable(u32 flags)
{
    const auto access = flags & 0x3u;
    return access == o_RDONLY || access == o_RDWR;
}

bool is_writable(u32 flags)
{
    const auto access = flags & 0x3u;
    return access == o_WRONLY || access == o_RDWR;
}

u32 access_for_open(u32 flags)
{
    u32 access = 0;
    if (is_readable(flags))
    {
        access |= fs::access_read;
    }
    if (is_writable(flags))
    {
        access |= fs::access_write;
    }
    return access;
}

} // namespace

Result<Fd> PosixService::open(std::string_view path, u32 flags, u32 mode)
{
    return openat(at_FDCWD, path, flags, mode);
}

Result<Fd> PosixService::openat(Fd dirfd, std::string_view path, u32 flags, u32 mode)
{
    return openat_limited(dirfd, path, flags, mode, ~u64{0});
}

Result<Fd> PosixService::openat_limited(
    Fd dirfd,
    std::string_view path,
    u32 flags,
    u32 mode,
    u64 max_regular_size,
    Truncation* deferred
)
{
    if (!initialized_ || vfs_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    const bool path_only = flags & o_PATH;
    if (path_only)
    {
        flags &= o_PATH | o_DIRECTORY | o_NOFOLLOW | o_CLOEXEC;
    }
    constexpr u32 allowed = o_PATH | o_WRONLY | o_RDWR | o_APPEND | o_NONBLOCK | o_CREAT | o_EXCL | o_NOFOLLOW | o_TRUNC
                            | o_CLOEXEC | o_DIRECTORY | o_NOCTTY;
    if ((flags & ~allowed) != 0 || (flags & 3u) == 3u || (flags & (o_CREAT | o_DIRECTORY)) == (o_CREAT | o_DIRECTORY))
    {
        return Status::invalid_argument("unsupported open flags or access mode");
    }
    // A deferred creation keeps the original cwd or dirfd across the wait.
    auto context = [&]() -> Result<HeldResolveContext>
    {
        if (deferred && deferred->create_from)
        {
            const auto start = *deferred->create_from;
            *deferred = {};
            return HeldResolveContext{{.start = start, .credentials = credentials(), .check_search = true}, start.node};
        }
        return path_context(dirfd, path);
    }();
    if (!context)
    {
        return context.status();
    }
    ReservedSlot fd(*scheduler_, resources());
    const bool service_open = path == "/dev/windows" && !(flags & o_CREAT) && window::reserved_open
                              && window::reserved_open(static_cast<u32>(getpid()), euid());
    auto description = fd.reserve_open(service_open);
    if (!description)
    {
        return description.status();
    }
    auto* reserved = scheduler_->open_description(description.value());
    PendingDescription pending(*scheduler_, description.value());
    bool created = false;
    const bool exclusive = (flags & (o_CREAT | o_EXCL)) == (o_CREAT | o_EXCL);
    const auto policy = (flags & o_NOFOLLOW) || exclusive ? fs::FinalComponent::no_follow : fs::FinalComponent::follow;
    context.value().for_change = (flags & o_CREAT) != 0;
    auto* alias = path_only ? nullptr : scheduler_->name_description(description.value());
    context.value().alias = alias;
    context.value().defer_alias = alias && !fs::notify::watches.load(std::memory_order_acquire);
    // A rename or unlink finds the name from here on, however long the open
    // takes. False if one came between the lookup and this.
    const auto named = [&](fs::PathReference& file) -> Result<bool>
    {
        if (!alias->original && !alias->self.filesystem)
        {
            const auto info = file.node()->query_metadata();
            if (!info)
            {
                return info.status();
            }
            alias->self = fs::notify::identify(*file.node(), info.value());
            alias->directory = info.value().type == fs::NodeType::directory;
        }
        return fs::notify::track(*alias);
    };
    fs::ModuleDevice walked{};
    auto open_node = [&]() -> Result<fs::PathReference>
    {
        // Creation already checks the leaf without following a final link.
        const auto leaf = exclusive ? path.substr(path.rfind('/') + 1) : std::string_view{};
        const bool drain = deferred && deferred->defer_create;
        const bool combined = (flags & o_CREAT) && !exclusive && !drain;
        const bool look = !combined && (leaf.empty() || leaf == "." || leaf == ".." || drain);
        // Another CPU can create the name after the lookup, and remove it again
        // before the next one. Bounded, should a provider contradict itself.
        for (usize attempt = 0;; ++attempt)
        {
            if (attempt && alias)
            {
                alias->reset();
            }
            if (look || combined)
            {
                walked = {};
                auto existing = combined ? vfs_->create_file(
                                               context.value(),
                                               path,
                                               mode & ~resources().file_mode_mask,
                                               context.value().credentials.uid,
                                               context.value().credentials.gid,
                                               policy == fs::FinalComponent::follow,
                                               &created,
                                               &walked
                                           )
                                         : vfs_->resolve(context.value(), path, policy, &walked);
                if (existing)
                {
                    if (created)
                    {
                        if (!fs::notify::tracked(*alias))
                        {
                            if (const auto listed = named(existing.value()); !listed)
                            {
                                return listed.status();
                            }
                        }
                        return existing;
                    }
                    if (exclusive)
                    {
                        return Status::already_exists("exclusive open path exists");
                    }
                    if (path_only)
                    {
                        return existing;
                    }
                    const auto current = named(existing.value());
                    if (!current)
                    {
                        return current.status();
                    }
                    if (current.value())
                    {
                        return existing;
                    }
                    // Nothing was done to the file yet: look again.
                    fs::notify::withdraw(*alias);
                    if (attempt == 16)
                    {
                        alias->reset(); // No name rather than a wrong one.
                        const auto listed = named(existing.value());
                        return listed ? std::move(existing) : Result<fs::PathReference>{listed.status()};
                    }
                    if (auto status = existing.value().release(); !status)
                    {
                        return status;
                    }
                    continue;
                }
                if (combined && existing.status().code() == StatusCode::already_exists && attempt < 16)
                {
                    continue;
                }
                if (combined || existing.status().code() != StatusCode::not_found || !(flags & o_CREAT)
                    || attempt == 16)
                {
                    return existing.status();
                }
                if (deferred && deferred->defer_create)
                {
                    deferred->create_from = context.value().take_start();
                    return Status::would_block("open awaits creation");
                }
            }
            auto fresh = vfs_->create_file(
                context.value(),
                path,
                mode & ~resources().file_mode_mask,
                context.value().credentials.uid,
                context.value().credentials.gid,
                policy == fs::FinalComponent::follow
            );
            if (fresh)
            {
                created = true;
                // The provider lists the name together with the entry.
                if (!path_only && !fs::notify::tracked(*alias))
                {
                    if (const auto current = named(fresh.value()); !current)
                    {
                        return current.status();
                    }
                }
                return fresh;
            }
            if (fresh.status().code() != StatusCode::already_exists || exclusive)
            {
                return fresh.status();
            }
        }
    };
    auto resolved = open_node();
    if (!resolved)
    {
        return resolved.status();
    }
    auto* node = resolved.value().node();
    const auto mount_id = resolved.value().handle().mount_id;
    if (node->ram_node())
    {
        // Keep the immutable name alive through withdrawal even on a failed open.
        reserved->node = resolved.value().take_node();
    }
    if (service_open)
    {
        const auto device = node->module_device();
        if (!device || device.major != fs::window_major || device.minor != fs::window_minor)
        {
            return Status::no_device("window service node");
        }
    }
    // Before the metadata: a device filesystem uses its nodes again, and the
    // open below fails unless the node still names what the access check saw.
    const auto terminal = node->terminal_node();
    const auto device = node->module_device();
    auto queried = node->query_metadata();
    if (!queried)
    {
        return queried.status();
    }
    // An empty slot can acquire a module device during the metadata query.
    if (node->module_device() != device || walked != device || (device && !device.generation))
    {
        return Status::no_device("module node changed during open");
    }
    if (device)
    {
        // The slot could have changed between lookup and the first generation read.
        // Moves may write the listed name by now: this lookup must not.
        context.value().alias = nullptr;
        auto again = vfs_->resolve(context.value(), path, policy);
        if (!again)
        {
            return again.status().code() == StatusCode::not_found ? Status::no_device("module name withdrawn")
                                                                  : again.status();
        }
        const bool same = again.value().handle() == resolved.value().handle();
        if (auto status = again.value().release(); !status)
        {
            return status;
        }
        if (!same)
        {
            return Status::no_device("module name changed during open");
        }
    }
    auto metadata = queried.value();
    if ((flags & o_DIRECTORY) != 0 && metadata.type != fs::NodeType::directory)
    {
        return Status::not_directory("path is not a directory");
    }
    if (!path_only && metadata.type == fs::NodeType::socket)
    {
        return Status::unsupported("filesystem socket nodes require the socket interface");
    }
    if (!path_only && metadata.type == fs::NodeType::symlink)
    {
        return Status::too_many_symlinks("open refuses the final symlink");
    }
    if (metadata.type == fs::NodeType::directory && (is_writable(flags) || (flags & (o_CREAT | o_TRUNC))))
    {
        return Status::is_directory("directory cannot be opened for write/create/truncate");
    }
    u32 required_access = access_for_open(flags);
    if ((flags & o_TRUNC) != 0 && metadata.type != fs::NodeType::fifo)
    {
        required_access |= fs::access_write;
    }
    if (!path_only && !created)
    {
        if (auto status = fs::require_access(metadata, context.value().credentials, required_access); !status.ok())
        {
            return status;
        }
    }
    // kernfs: a read-only kernel attribute opened for writing is EACCES, even
    // for root (Linux kernfs_fop_open). A writable control node opens as usual.
    const auto control = node->control_node();
    if (control.kind == fs::ControlNodeKind::attribute && is_writable(flags))
    {
        return Status::denied("kernel attribute is read-only");
    }
    // A terminal node becomes a terminal description through the scheduler,
    // which re-validates it; the description never holds the node. O_TRUNC is
    // ignored and the open-only flags are not kept (Linux do_dentry_open).
    if (!path_only && terminal.kind != fs::TerminalNodeKind::none)
    {
        // Terminals report no events.
        fs::notify::withdraw(*alias);
        reserved->alias = nullptr;
        if (auto status = resolved.value().release(); !status.ok())
        {
            return status;
        }
        const sched::TerminalOpenRequest request{
            .node = terminal,
            .flags = flags & ~(o_CLOEXEC | o_NOCTTY | o_CREAT | o_EXCL | o_TRUNC),
            .readable = is_readable(flags),
            .writable = is_writable(flags),
            .no_controlling_terminal = (flags & o_NOCTTY) != 0,
            .large_file = max_regular_size > 0x7fff'ffffu,
            .euid = euid(),
            .egid = egid()
        };
        auto bound = scheduler_->open_terminal(getpid(), description.value(), request);
        if (!bound)
        {
            return bound.status();
        }
        static_cast<void>(reserved->path.assign(path));
        const auto number = fd.fd();
        if (auto status = fd.publish(pending, (flags & o_CLOEXEC) != 0); !status.ok())
        {
            return status;
        }
        return number;
    }
    if (!path_only && metadata.type == fs::NodeType::regular && metadata.size > max_regular_size)
    {
        return Status::overflow("regular file exceeds selected open size policy");
    }
    // A RAM lookup already owns the node. Other providers can fail path cleanup.
    if (!node->ram_node())
    {
        if (auto status = node->retain(); !status.ok())
        {
            return status;
        }
        reserved->node = node;
    }
    // A native module's character device node: the module opens a file for
    // this description (docs/modules/module-files.md). Recorded at once, so
    // that a failure below releases it with the description.
    sched::ModuleFileHandle module_file{};
    if (!path_only && device)
    {
        const auto identity = user_credentials();
        const ModuleCall call{
            &resources().native_space,
            static_cast<u32>(getpid()),
            static_cast<u32>(gettid()),
            identity.uid,
            identity.gid,
            identity.euid,
            identity.egid,
            (resources().personality == sched::UserPersonality::linux ? u32{module_call_linux} : 0U)
                | ((flags & o_NONBLOCK) ? u32{module_call_nonblock} : 0U)
                | (service_open ? u32{module_call_window_service} : 0U),
            0
        };
        auto opened =
            fs::kernel_module_files.open_node(device.node, flags & (3U | o_NONBLOCK), call, device.generation);
        if (!opened)
        {
            return opened.status();
        }
        module_file = opened.value();
        reserved->module_file = module_file;
        reserved->event_queue = device.major == fs::events_major && device.minor == fs::events_minor;
    }
    // Character devices of modules ignore O_TRUNC, as Linux's do.
    const bool truncating = metadata.type != fs::NodeType::fifo && !created && !module_file && (flags & o_TRUNC) != 0;
    if (truncating)
    {
        if (metadata.type != fs::NodeType::regular && metadata.type != fs::NodeType::device)
        {
            return Status::invalid_argument("cannot truncate non-regular file");
        }
        if (!deferred)
        {
            if (auto status = node->truncate(0); !status.ok())
            {
                return status;
            }
        }
    }

    // The reserved description keeps the node pinned. Finish fallible path
    // cleanup before publishing the fd; rollback consumes its remaining pin.
    if (auto status = resolved.value().release(); !status.ok())
    {
        return status;
    }

    sched::SchedulerState::FileOpen entry{};
    entry.readable = !path_only && is_readable(flags);
    entry.writable = is_writable(flags);
    entry.large_file = !path_only && max_regular_size > 0x7fff'ffffu;
    entry.flags = flags & ~(o_CLOEXEC | o_NOCTTY);
    entry.node = node;
    if (!path_only)
    {
        alias->truncated = truncating;
    }
    entry.mount_id = mount_id;
    entry.inode = metadata.attributes.inode;
    entry.control = control; // A cpu_online write goes to the hotplug service.
    // Diagnostic only: identity is carried by the retained node and mount.
    PathString saved_path;
    bool known = true;
    if (path.front() != '/')
    {
        const auto start = context.value().start;
        if (start.node && dirfd != at_FDCWD)
        {
            const auto directory = pin(dirfd);
            known = directory && directory->node == start.node && !directory->open_path().empty();
            if (known)
            {
                known = saved_path.assign(directory->open_path()).ok();
            }
        }
        else if (start.node)
        {
            known = working_path(start, saved_path);
        }
        if (known && (saved_path.empty() || saved_path.view().back() != '/'))
        {
            known = static_cast<bool>(saved_path.append('/'));
        }
    }
    if (!known || !saved_path.append(path))
    {
        saved_path.clear();
    }
    entry.path = saved_path.view();
    // Only a FIFO or deferred truncation needs the finished file before publication.
    const auto number = fd.fd();
    if ((metadata.type != fs::NodeType::fifo || path_only) && !(truncating && deferred))
    {
        if (auto status = fd.publish(pending, flags & o_CLOEXEC, &entry); !status)
        {
            return status;
        }
        return number;
    }
    if (auto status = scheduler_->finish_file_description(description.value(), entry); !status)
    {
        return status;
    }
    if (metadata.type == fs::NodeType::fifo && !path_only)
    {
        if (auto status = scheduler_->attach_fifo(description.value(), flags & o_NONBLOCK, euid(), egid()); !status)
        {
            return status;
        }
        if (!(flags & o_NONBLOCK) && reserved->fifo_peer_generation)
        {
            if (deferred)
            {
                *deferred = {fd.take(), pending.take(), nullptr, flags, max_regular_size};
            }
            return Status::would_block("FIFO open awaits peer");
        }
    }
    if (truncating && deferred)
    {
        *deferred = {fd.take(), pending.take(), nullptr, flags, max_regular_size};
        return Status::would_block("open awaits truncation");
    }
    if (auto status = fd.publish(pending, (flags & o_CLOEXEC) != 0); !status.ok())
    {
        return status;
    }
    return number;
}

Result<std::array<Fd, 2>> PosixService::pipe(u32 flags)
{
    if (scheduler_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if ((flags & ~(o_CLOEXEC | o_NONBLOCK)) != 0)
    {
        return Status::invalid_argument("unsupported pipe flags");
    }
    return scheduler_->create_pipe(resources(), (flags & o_CLOEXEC) != 0, flags & o_NONBLOCK, euid(), egid());
}

Result<std::array<Fd, 2>> PosixService::unix_socketpair(u32 flags, bool datagram)
{
    if (scheduler_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if ((flags & ~(o_CLOEXEC | o_NONBLOCK)) != 0)
    {
        return Status::invalid_argument("unsupported AF_UNIX socket flags");
    }
    return scheduler_->create_unix_socketpair(
        resources(),
        (flags & o_CLOEXEC) != 0,
        flags & o_NONBLOCK,
        {getpid(), euid(), egid()},
        datagram
    );
}

Result<Fd> PosixService::unix_socket(u32 flags, bool datagram)
{
    if (!initialized_ || !scheduler_)
    {
        return Status::not_initialized("UNIX socket owner is unavailable");
    }
    if (flags & ~(o_CLOEXEC | o_NONBLOCK))
    {
        return Status::invalid_argument("unsupported UNIX socket flags");
    }
    return scheduler_->create_unix_socket(resources(), (flags & o_CLOEXEC) != 0, flags & o_NONBLOCK, datagram);
}

Status PosixService::bind_unix_description(u16 description, std::string_view path)
{
    if (!initialized_ || !scheduler_ || !vfs_)
    {
        return Status::not_initialized("UNIX binding owner is unavailable");
    }
    if (!path.empty() && !path.front())
    {
        return scheduler_->bind_unix_abstract(description, path);
    }
    // The caller pins the description across filesystem callbacks.
    if (auto admitted = scheduler_->reserve_unix_bind(description, path); !admitted)
    {
        return admitted;
    }
    auto bind = [&]() -> Status
    {
        auto context = path_context(at_FDCWD, path);
        if (!context)
        {
            return context.status();
        }
        auto node = vfs_->create_socket(context.value(), path, 0777u & ~resources().file_mode_mask);
        if (!node)
        {
            return node.status();
        }
        return scheduler_->bind_unix_socket(description, std::move(node.value()), path);
    };
    auto result = bind();
    if (!result)
    {
        scheduler_->cancel_unix_bind(description);
    }
    return result;
}

Status PosixService::listen_unix_description(u16 description, usize backlog)
{
    if (!scheduler_)
    {
        return Status::not_initialized("UNIX listener owner is unavailable");
    }
    return scheduler_->listen_unix_socket(description, backlog, {getpid(), euid(), egid()});
}

Result<bool> PosixService::connect_unix_description(u16 description, std::string_view path, u64* wait_key)
{
    if (!initialized_ || !scheduler_ || !vfs_)
    {
        return Status::not_initialized("UNIX connect owner is unavailable");
    }
    if (!path.empty() && !path.front())
    {
        const auto status =
            scheduler_->connect_unix_socket(description, nullptr, {getpid(), euid(), egid()}, path, wait_key);
        if (!status && status.code() != StatusCode::not_found)
        {
            return status;
        }
        return static_cast<bool>(status);
    }
    auto context = path_context(at_FDCWD, path);
    if (!context)
    {
        return context.status();
    }
    auto node = vfs_->resolve_socket(context.value(), path);
    if (!node)
    {
        return node.status();
    }
    const auto connected =
        scheduler_->connect_unix_socket(description, &node.value(), {getpid(), euid(), egid()}, {}, wait_key);
    if (connected)
    {
        return true;
    }
    if (connected.code() == StatusCode::not_found)
    {
        return false;
    }
    return connected;
}

Result<sched::UnixAccept> PosixService::prepare_unix_accept(u16 description, u32 flags)
{
    if (!scheduler_)
    {
        return Status::not_initialized("UNIX accept owner is unavailable");
    }
    if (flags & ~(o_CLOEXEC | o_NONBLOCK))
    {
        return Status::invalid_argument("unsupported UNIX accept flags");
    }
    return scheduler_->prepare_unix_accept(resources(), description, (flags & o_CLOEXEC) != 0, flags & o_NONBLOCK);
}

Result<sched::UnixPeerCredentials> PosixService::unix_peer_credentials(u16 description) const
{
    if (!scheduler_)
    {
        return Status::not_initialized("UNIX credentials owner is unavailable");
    }
    return scheduler_->unix_peer_credentials(description);
}

Result<usize> PosixService::send_unix_rights(
    Fd fd,
    std::span<const std::byte> payload,
    std::span<const Fd> descriptors,
    bool nonblocking,
    std::string_view destination,
    u64* wait_key,
    const sched::OpenFileDescription* expected
)
{
    if (!scheduler_)
    {
        return Status::not_initialized("POSIX scheduler is unavailable");
    }
    const auto send = [&](const fs::SocketPathReference* node)
    {
        return scheduler_->send_unix_rights(
            resources(),
            fd,
            payload,
            descriptors,
            nonblocking,
            {getpid(), uid(), gid()},
            node,
            destination,
            wait_key,
            expected
        );
    };
    if (destination.empty() || !destination.front())
    {
        return send(nullptr);
    }
    auto context = path_context(at_FDCWD, destination);
    if (!context)
    {
        return context.status();
    }
    auto node = vfs_->resolve_socket(context.value(), destination);
    if (!node)
    {
        return node.status();
    }
    return send(&node.value());
}

Result<sched::UnixReceive> PosixService::prepare_unix_receive(
    Fd fd,
    std::span<std::byte> preview,
    usize descriptor_capacity,
    bool peek,
    bool close_on_exec,
    bool nonblocking,
    usize credential_capacity,
    const sched::OpenFileDescription* expected
)
{
    if (!scheduler_)
    {
        return Status::not_initialized("POSIX scheduler is unavailable");
    }
    return scheduler_->prepare_unix_receive(
        resources(),
        fd,
        preview,
        descriptor_capacity,
        peek,
        close_on_exec,
        nonblocking,
        credential_capacity,
        expected
    );
}

Result<Fd> PosixService::install_native_udp(u32 handle, bool close_on_exec, bool nonblocking)
{
    if (!initialized_ || !scheduler_ || !handle)
    {
        return Status::not_initialized("native UDP descriptor owner is unavailable");
    }
    ReservedSlot fd(*scheduler_, resources());
    if (auto status = fd.reserve(); !status)
    {
        return status;
    }
    auto description = scheduler_->allocate_description(
        sched::OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = true,
            .flags = o_RDWR | (nonblocking ? o_NONBLOCK : 0U),
            .native_udp_handle = handle
        }
    );
    if (!description)
    {
        return description.status();
    }
    const auto number = fd.fd();
    const auto published = fd.publish(description.value(), close_on_exec);
    if (!published)
    {
        // Zero-reference reservations still belong to the caller, including
        // the endpoint; the caller closes that endpoint on this failure.
        scheduler_->discard_description(description.value());
        return published;
    }
    return number;
}

Result<Fd> PosixService::install_desktop(sched::DesktopHandle handle, bool close_on_exec, bool nonblocking)
{
    if (!initialized_ || !scheduler_ || !handle)
    {
        if (scheduler_)
        {
            scheduler_->discard_desktop_object(handle);
        }
        return Status::not_initialized("desktop descriptor owner is unavailable");
    }
    ReservedSlot fd(*scheduler_, resources());
    if (auto status = fd.reserve(); !status)
    {
        scheduler_->discard_desktop_object(handle);
        return status;
    }
    auto description = scheduler_->allocate_description(
        sched::OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = handle.kind != sched::DesktopKind::inotify,
            .flags = (handle.kind == sched::DesktopKind::inotify ? o_RDONLY : o_RDWR) | (nonblocking ? o_NONBLOCK : 0U),
            .desktop = handle
        }
    );
    if (!description)
    {
        scheduler_->discard_desktop_object(handle);
        return description.status();
    }
    const auto number = fd.fd();
    if (auto published = fd.publish(description.value(), close_on_exec); !published)
    {
        scheduler_->discard_description(description.value());
        scheduler_->discard_desktop_object(handle);
        return published;
    }
    return number;
}

Result<Fd> PosixService::install_module_file(sched::ModuleFileHandle handle, u32 flags, bool close_on_exec)
{
    if (!initialized_ || !scheduler_ || !handle)
    {
        return Status::not_initialized("module file descriptor owner is unavailable");
    }
    ReservedSlot fd(*scheduler_, resources());
    if (auto status = fd.reserve(); !status)
    {
        return status;
    }
    const u32 access = flags & 3U;
    auto description = scheduler_->allocate_description(
        sched::OpenFileDescription{
            .used = true,
            .readable = access != o_WRONLY,
            .writable = access != o_RDONLY,
            .flags = access | (flags & o_NONBLOCK),
            .module_file = handle
        }
    );
    if (!description)
    {
        return description.status();
    }
    const auto number = fd.fd();
    if (auto published = fd.publish(description.value(), close_on_exec); !published)
    {
        // The description owns no reference until it is published.
        auto* open = scheduler_->open_description(description.value());
        if (open)
        {
            open->module_file = {};
        }
        scheduler_->discard_description(description.value());
        return published;
    }
    return number;
}

Result<sched::ModuleFileHandle> PosixService::module_file_of(Fd fd) const
{
    if (!initialized_ || !scheduler_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    // A pin under the files lock: a sibling thread may close the slot.
    auto pinned = scheduler_->pin_descriptor(const_cast<PosixService*>(this)->resources(), fd, true);
    const auto* description = pinned.get();
    if (!description || !description->used || !description->module_file)
    {
        return Status::bad_descriptor("descriptor does not name a module file");
    }
    return description->module_file;
}

Result<Fd> PosixService::memfd_create(std::string_view name, u32 flags)
{
    if (!initialized_ || !scheduler_ || !scheduler_->shared_memory_files())
    {
        return Status::not_initialized("shared file descriptor owner is unavailable");
    }
    if (flags & ~(mfd_CLOEXEC | mfd_ALLOW_SEALING))
    {
        return Status::invalid_argument("unsupported shared file creation flag");
    }
    ReservedSlot fd(*scheduler_, resources());
    if (auto status = fd.reserve(); !status)
    {
        return status;
    }
    auto& service = *scheduler_->shared_memory_files();
    auto reservation = service.reserve(name, euid(), egid());
    if (!reservation)
    {
        return reservation.status();
    }
    auto handle = reservation.value().publish();
    if (!handle)
    {
        return handle.status();
    }
    // Linux memfd_create: without MFD_ALLOW_SEALING no seal can ever be added.
    if (!(flags & mfd_ALLOW_SEALING))
    {
        if (auto sealed = service.add_seals(handle.value(), user::native::SharedMemoryFiles::seal_seal); !sealed)
        {
            static_cast<void>(service.release_description(handle.value()));
            return sealed;
        }
    }
    auto description = scheduler_->allocate_description(
        sched::OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = true,
            .large_file = true,
            .flags = o_RDWR,
            .native_shared_file = handle.value()
        }
    );
    if (!description)
    {
        static_cast<void>(service.release_description(handle.value()));
        return description.status();
    }
    if (auto status = scheduler_->retain_description(description.value()); !status)
    {
        scheduler_->discard_description(description.value());
        static_cast<void>(service.release_description(handle.value()));
        return status;
    }
    PendingDescription pending(*scheduler_, description.value());
    const auto number = fd.fd();
    if (auto status = fd.publish(pending, (flags & mfd_CLOEXEC) != 0); !status)
    {
        return status;
    }
    return number;
}

Result<DescriptorReadiness> PosixService::ready_events(Fd fd, ReadyEvents requested) const
{
    if (!scheduler_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    const auto pinned = pin(fd);
    return ready_description(pinned ? pinned.id() : sched::invalid_description, requested);
}

Result<DescriptorReadiness> PosixService::ready_description(u16 id, ReadyEvents requested) const
{
    return poll_description<ReadinessPolicy::native>(id, requested);
}

namespace
{
template <ReadinessPolicy Policy, typename Source>
Result<DescriptorReadiness> provider_readiness(
    sched::SchedulerState& scheduler,
    u16 id,
    const Source* entry,
    ReadyEvents requested
)
{
    DescriptorReadiness ready{};
    if (entry->pty_endpoint)
    {
        // Both personalities share the terminal mapping (docs/modules/tty.md section 10).
        auto state = scheduler.pty_readiness(entry->pty_endpoint);
        if (!state)
        {
            return state.status();
        }
        if (state.value().readable)
        {
            ready.events |= requested & ReadyEvents::readable;
        }
        if (state.value().writable)
        {
            ready.events |= requested & ReadyEvents::writable;
        }
        if (state.value().hangup)
        {
            ready.events |= ReadyEvents::hangup;
        }
        if (state.value().error)
        {
            ready.events |= ReadyEvents::error;
        }
        return ready;
    }
    if (entry->native_shared_file)
    {
        auto* service = scheduler.shared_memory_files();
        if (!service || !service->valid(entry->native_shared_file))
        {
            return Status::bad_descriptor("shared file readiness lost its owner");
        }
        ready.events = requested & (ReadyEvents::readable | ReadyEvents::writable);
        return ready;
    }
    if (entry->unix_endpoint || entry->unix_write_pipe != sched::invalid_description)
    {
        auto state = scheduler.unix_socket_readiness(id, Policy == ReadinessPolicy::linux);
        if (!state)
        {
            return state.status();
        }
        if (state.value().readable)
        {
            ready.events |= requested & ReadyEvents::readable;
        }
        if (state.value().writable)
        {
            ready.events |= requested & ReadyEvents::writable;
        }
        if (state.value().hangup)
        {
            ready.events |= ReadyEvents::hangup;
        }
        if (state.value().error)
        {
            ready.events |= ReadyEvents::error;
        }
        return ready;
    }
    if (entry->pipe != sched::invalid_description)
    {
        auto incoming = scheduler.pipe_readiness(entry->pipe);
        if (!incoming)
        {
            return incoming.status();
        }
        const auto state = incoming.value();
        if (entry->readable)
        {
            if (state.buffered || (Policy == ReadinessPolicy::native && !state.writers))
            {
                ready.events |= requested & ReadyEvents::readable;
            }
            if (!state.writers && (!entry->node || entry->fifo_peer_generation != state.writer_generation))
            {
                ready.events |= ReadyEvents::hangup;
            }
        }
        if (entry->writable)
        {
            if (Policy == ReadinessPolicy::linux ? state.available >= sched::pipe_capacity
                                                 : state.available && state.readers)
            {
                ready.events |= requested & ReadyEvents::writable;
            }
            if (!state.readers)
            {
                ready.events |= ReadyEvents::error;
            }
        }
        return ready;
    }
    if (entry->input_console)
    {
        ready.console_input = true;
        // Like n_tty_poll, whatever the access mode: the console always has room.
        ready.events = requested & ReadyEvents::writable;
        return ready;
    }
    if (entry->console)
    {
        ready.events = requested & ReadyEvents::writable;
        return ready;
    }
    // epoll_ctl rejects regular files and directories. Only a pin protects a node lookup.
    if constexpr (std::same_as<Source, sched::OpenFileDescription>)
    {
        if (entry->node)
        {
            auto metadata = entry->node->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            const auto type = metadata.value().type;
            if (type == fs::NodeType::regular || type == fs::NodeType::directory || type == fs::NodeType::device)
            {
                // Regular filesystem I/O completes synchronously, including EOF
                // and access-mode errors; poll readiness does not grant access.
                // The devices that can wait have their providers above. The rest,
                // such as /dev/null, are always ready.
                ready.events = requested & (ReadyEvents::readable | ReadyEvents::writable);
                return ready;
            }
        }
    }
    return Status::unsupported("descriptor has no readiness provider");
}

} // namespace

template <ReadinessPolicy Policy>
Result<DescriptorReadiness> PosixService::poll_description(u16 id, ReadyEvents requested) const
{
    if (!scheduler_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    const auto* entry = scheduler_->referenced_description(id);
    if (!entry)
    {
        return DescriptorReadiness{.events = ReadyEvents::invalid};
    }
    return provider_readiness<Policy>(*scheduler_, id, entry, requested);
}

Result<DescriptorReadiness> PosixService::epoll_readiness(
    u16 id,
    const sched::PollSource& source,
    ReadyEvents requested
) const
{
    return provider_readiness<ReadinessPolicy::linux>(*scheduler_, id, &source, requested);
}

template Result<DescriptorReadiness> PosixService::poll_description<ReadinessPolicy::native>(u16, ReadyEvents) const;
template Result<DescriptorReadiness> PosixService::poll_description<ReadinessPolicy::linux>(u16, ReadyEvents) const;

Status PosixService::close(Fd fd)
{
    return scheduler_ == nullptr ? Status::not_initialized("POSIX service not initialized")
                                 : scheduler_->close_descriptor(resources(), fd);
}

Status PosixService::close_range(Fd first, Fd last)
{
    if (first < 0 || last < first)
    {
        return Status::invalid_argument("invalid close range");
    }
    if (scheduler_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    // Slots are cleared under the files lock a batch at a time and released
    // after it is dropped (spec 3.6 RetireList).
    const auto capped = static_cast<usize>(last) >= max_open_files ? max_open_files - 1 : static_cast<usize>(last);
    static_cast<void>(scheduler_->close_descriptor_range(resources(), first, static_cast<Fd>(capped)));
    return Status::success();
}

Result<Fd> PosixService::duplicate(Fd fd, Fd minimum, u32 flags)
{
    if (flags & ~o_CLOEXEC)
    {
        return Status::invalid_argument("unsupported duplicate flags");
    }
    // Pinned until the duplicate holds its own reference.
    const auto pinned = pin(fd);
    const auto* entry = pinned.get();
    if (entry == nullptr || !entry->used)
    {
        return Status::invalid_argument("bad file descriptor");
    }
    ReservedSlot target(*scheduler_, resources());
    if (auto status = target.reserve(minimum); !status)
    {
        return status;
    }
    const auto number = target.fd();
    if (auto status = target.publish(pinned.id(), (flags & o_CLOEXEC) != 0); !status.ok())
    {
        return status;
    }
    return number;
}

Result<Fd> PosixService::duplicate_to(Fd fd, Fd target, u32 flags)
{
    {
        const auto pinned = pin(fd);
        if (!pinned || !pinned->used)
        {
            return Status::invalid_argument("bad file descriptor");
        }
    }
    if (fd == target)
    {
        return target; // Takes no number, so a limit lowered below it is no matter.
    }
    if (target < 0 || target >= resources().limits.descriptors())
    {
        return Status::invalid_argument("target file descriptor out of range");
    }
    if (auto status = copy_descriptor(fd, target, flags); !status.ok())
    {
        return status;
    }
    return target;
}

FileWriteGuard::FileWriteGuard(const sched::OpenFileDescription* entry)
{
    if (entry)
    {
        gate_ = &writer_gate(*entry);
        status_ = gate_->enter();
    }
}

FileWriteGuard::~FileWriteGuard()
{
    if (gate_ && status_)
    {
        gate_->leave();
    }
}

Result<usize> PosixService::read(Fd fd, std::span<std::byte> out)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (entry == nullptr || !entry->used || !entry->readable)
    {
        return Status::invalid_argument("file descriptor is not readable");
    }
    if (entry->pty_endpoint)
    {
        return scheduler_->read_pty_description(pinned.id(), out);
    }
    if (entry->unix_datagram)
    {
        auto received = prepare_unix_receive(fd, out, 0, false, false, false, ~usize{0}, entry);
        if (!received)
        {
            return received.status();
        }
        return received.value().commit();
    }
    if (entry->pipe != sched::invalid_description)
    {
        return scheduler_->read_pipe(entry->pipe, out, (entry->flags & o_NONBLOCK) != 0);
    }
    if (entry->input_console)
    {
        return Status::would_block("stdin has no buffered data");
    }
    if (!entry->node && !entry->native_shared_file)
    {
        return Status::invalid_argument("file descriptor has no backing node");
    }
    const sched::DescriptionPositionGuard position(scheduler_->position_lock(entry));
    auto result = read_held(*entry, out);
    if (result)
    {
        entry->set_position(entry->offset + result.value());
    }
    return result;
}

bool PosixService::file_backed(const FileDescriptor& entry, bool writing)
{
    if (!entry.used || !(writing ? entry.writable : entry.readable) || entry.pty_endpoint
        || entry.pipe != sched::invalid_description || entry.input_console || (writing && entry.console))
    {
        return false;
    }
    return entry.native_shared_file || entry.node;
}

sched::DescriptionPositionLock* PosixService::file_position_lock(FileDescriptor* entry, bool writing)
{
    return entry && file_backed(*entry, writing) ? scheduler_->position_lock(entry) : nullptr;
}

Result<usize> PosixService::read_held(const FileDescriptor& entry, std::span<std::byte> out)
{
    auto* lock = file_backed(entry, false) ? scheduler_->position_lock(&entry) : nullptr;
    if (!lock || !lock->owned_by_current_cpu())
    {
        return Status::denied("held read without this description's position lock");
    }
    if (!entry.native_shared_file)
    {
        return read_node(entry, out);
    }
    auto* service = scheduler_->shared_memory_files();
    return service ? service->read(entry.native_shared_file, entry.offset, out)
                   : Result<usize>{Status::not_initialized("shared file owner is unavailable")};
}

Result<usize> PosixService::write_held(FileDescriptor& entry, std::span<const std::byte> in)
{
    return write_held(entry, in, (entry.flags & o_APPEND) != 0);
}

Result<usize> PosixService::write_held(FileDescriptor& entry, std::span<const std::byte> in, bool append)
{
    auto* lock = file_position_lock(&entry, true);
    if (!lock || !lock->owned_by_current_cpu() || !writer_gate(entry).owned_by_current_cpu())
    {
        return Status::denied("held write without position and file locks");
    }
    return entry.native_shared_file ? write_shared(entry, in, append) : write_node(entry, in, append);
}

Result<usize> PosixService::write_shared(FileDescriptor& entry, std::span<const std::byte> in, bool append)
{
    auto* service = scheduler_->shared_memory_files();
    if (!service)
    {
        return Status::not_initialized("shared file owner is unavailable");
    }
    if (in.empty())
    {
        return usize{0};
    }
    if (auto status = service->check_write(entry.native_shared_file, in.size()); !status)
    {
        return status;
    }
    if (append)
    {
        auto appended = service->append(entry.native_shared_file, in);
        if (!appended)
        {
            return appended.status();
        }
        entry.set_position(appended.value().offset + appended.value().count);
        return appended.value().count;
    }
    auto result = service->write(entry.native_shared_file, entry.offset, in);
    if (result)
    {
        entry.set_position(entry.offset + result.value());
    }
    return result;
}

Result<usize> PosixService::read_node(const FileDescriptor& entry, std::span<std::byte> out)
{
    // Providers return at most one FileBuffer per call. As on Linux, a read
    // fills the request until a provider returns a short chunk (end of file).
    usize count = 0;
    while (count < out.size())
    {
        const usize wanted = out.size() - count;
        auto data = entry.node->read_chunk(entry.offset + count, out.subspan(count));
        if (!data)
        {
            if (count)
            {
                break;
            }
            return data.status();
        }
        const auto chunk = data.value();
        if (chunk > wanted)
        {
            return Status::io_error("provider exceeded read capacity");
        }
        count += chunk;
        if (chunk < (wanted < fs::max_file_data ? wanted : fs::max_file_data))
        {
            break;
        }
    }
    return fs::notify::transferred(entry, fs::notify::access, count);
}

Result<usize> PosixService::copy_to_stream(const sched::OpenFileDescription& target, std::span<const std::byte> data)
{
    if (target.native_tcp_handle)
    {
        const net::ServiceScope scope(net::ServiceScope::Access::update);
        auto* service = scheduler_->native_tcp_service();
        if (!service)
        {
            return Status::bad_descriptor("no TCP service");
        }
        return service->write(target.native_tcp_handle, data);
    }
    const bool socket = target.unix_write_pipe != sched::invalid_description;
    return scheduler_->write_pipe_fragment(
        socket ? target.unix_write_pipe : target.pipe,
        data,
        false,
        socket ? sched::UnixPeerCredentials{getpid(), uid(), gid()} : sched::UnixPeerCredentials{}
    );
}

Result<usize> PosixService::write(Fd fd, std::span<const std::byte> in)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (entry == nullptr || !entry->used || !entry->writable)
    {
        return Status::invalid_argument("file descriptor is not writable");
    }
    if (entry->pty_endpoint)
    {
        return scheduler_->write_pty_description(pinned.id(), in);
    }
    if (entry->unix_datagram)
    {
        return send_unix_rights(fd, in, {}, true, {}, nullptr, entry);
    }
    if (entry->pipe != sched::invalid_description)
    {
        return scheduler_->write_pipe(
            entry->unix_write_pipe != sched::invalid_description ? entry->unix_write_pipe : entry->pipe,
            in,
            (entry->flags & o_NONBLOCK) != 0,
            entry->unix_write_pipe == sched::invalid_description,
            entry->unix_write_pipe == sched::invalid_description ? sched::UnixPeerCredentials{}
                                                                 : sched::UnixPeerCredentials{getpid(), uid(), gid()}
        );
    }
    if (entry->console)
    {
        const auto* text = reinterpret_cast<const char*>(in.data());
        if (auto status = console_->write(std::string_view{text, in.size()}); !status.ok())
        {
            return status;
        }
        return in.size();
    }
    if (!entry->node && !entry->native_shared_file)
    {
        return Status::invalid_argument("file descriptor has no backing node");
    }
    const sched::DescriptionPositionGuard position(scheduler_->position_lock(entry));
    const FileWriteGuard writer(entry);
    return writer.status() ? write_held(*entry, in) : Result<usize>{writer.status()};
}

Result<usize> PosixService::write_node(FileDescriptor& entry, std::span<const std::byte> in, bool append)
{
    if (in.empty())
    {
        return usize{0};
    }
    usize offset = entry.offset;
    if (!append && in.size() > ~usize{0} - offset)
    {
        return Status::overflow("write offset overflow");
    }
    const auto count = entry.node->write_some(offset, in, append);
    if (count)
    {
        entry.set_position(offset + count.value());
    }
    return fs::notify::transferred(entry, fs::notify::modify, count);
}

Status PosixService::fsync(Fd fd)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    if (entry->native_shared_file)
    {
        return Status::unsupported("volatile shared file synchronization is not admitted");
    }
    if (!entry->node || entry->pipe != sched::invalid_description)
    {
        return Status::invalid_argument("file descriptor does not support synchronization");
    }
    return entry->node->sync();
}

Status PosixService::sync_persistent(Fd fd)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    if (entry->native_shared_file || !entry->node)
    {
        return Status::unsupported("file descriptor has no persistent storage provider");
    }
    return entry->node->sync_persistent();
}

Status PosixService::ftruncate(Fd fd, usize size)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used || !entry->writable)
    {
        return Status::bad_descriptor("file descriptor is not writable");
    }
    if (entry->native_shared_file)
    {
        auto* service = scheduler_->shared_memory_files();
        return service ? service->initialize_size(entry->native_shared_file, size)
                       : Status::not_initialized("shared file owner is unavailable");
    }
    if (!entry->node || entry->pipe != sched::invalid_description)
    {
        return Status::invalid_argument("file descriptor cannot be truncated");
    }
    auto status = entry->node->truncate(size);
    if (status)
    {
        fs::notify::io(*entry, fs::notify::modify);
    }
    return status;
}

Status PosixService::truncate(std::string_view path, usize size, Truncation* pending)
{
    // On the node: a program at its open files limit can still truncate.
    if (!initialized_ || vfs_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    fs::notify::PathAlias local;
    auto& alias = pending ? pending->alias : local;
    alias = {};

    struct Guard
    {
        fs::notify::PathAlias* alias;

        ~Guard()
        {
            if (alias)
            {
                fs::notify::unfollow(*alias);
            }
        }
    } guard{&alias};

    const bool reporting = pending || fs::notify::watches.load(std::memory_order_acquire);
    auto resolved = resolve_node(at_FDCWD, path, fs::FinalComponent::follow, reporting ? &alias : nullptr);
    if (!resolved)
    {
        return resolved.status();
    }
    auto* node = resolved.value().node();
    const auto metadata = node->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type == fs::NodeType::directory)
    {
        return Status::is_directory("directory cannot be truncated");
    }
    if (metadata.value().type != fs::NodeType::regular)
    {
        return Status::invalid_argument("only a regular file can be truncated");
    }
    if (auto status = fs::require_access(metadata.value(), credentials(), fs::access_write); !status.ok())
    {
        return status;
    }
    if (node->control_node().kind == fs::ControlNodeKind::attribute)
    {
        return Status::denied("kernel attribute is read-only");
    }
    if (reporting && !alias.self.filesystem)
    {
        alias.self = fs::notify::identify(*node, metadata.value());
    }
    if (pending)
    {
        if (node->ram_node())
        {
            // Keep the walk's reference through any wait for the writer.
            pending->node = resolved.value().take_node();
        }
        else
        {
            if (auto status = node->retain(); !status)
            {
                return status;
            }
            if (auto status = resolved.value().release(); !status)
            {
                static_cast<void>(node->release());
                return status;
            }
            pending->node = node;
        }
        // The wait can outlast the first watch.
        if (!alias.followed && !fs::notify::follow(alias))
        {
            alias.name.clear();
        }
        guard.alias = nullptr;
        return Status::would_block("path awaits truncation");
    }
    const auto status = node->truncate(size);
    if (status && reporting)
    {
        fs::notify::report(alias, fs::notify::modify);
    }
    const auto released = resolved.value().release();
    return status ? released : status;
}

Result<Fd> PosixService::finish_truncate(Truncation& pending, usize size)
{
    const bool opening = static_cast<bool>(pending.slot);
    auto* entry = opening ? scheduler_->open_description(pending.description) : nullptr;
    auto* node = entry ? entry->node : pending.node;
    if (!node)
    {
        return Status::bad_descriptor("lost truncation target");
    }
    auto info = node->query_metadata();
    if (!info)
    {
        return info.status();
    }
    if (info.value().type != fs::NodeType::regular && !(opening && info.value().type == fs::NodeType::device))
    {
        return Status::invalid_argument("invalid truncation target");
    }
    const auto access = opening ? access_for_open(pending.flags) : 0u;
    if (auto status = fs::require_access(info.value(), credentials(), access | fs::access_write); !status)
    {
        return status;
    }
    if (opening && info.value().type == fs::NodeType::regular && info.value().size > pending.maximum)
    {
        return Status::overflow("regular file exceeds selected open size policy");
    }
    if (auto status = node->truncate(size); !status)
    {
        return status;
    }
    return publish_truncate(pending);
}

Result<Fd> PosixService::publish_truncate(Truncation& pending)
{
    if (!pending.slot)
    {
        if (!pending.node)
        {
            return Status::bad_descriptor("lost truncation target");
        }
        fs::notify::report(pending.alias, fs::notify::modify);
        fs::notify::unfollow(pending.alias);
        auto status = std::exchange(pending.node, nullptr)->release();
        return status ? Result<Fd>{0} : Result<Fd>{status};
    }
    const auto fd = pending.slot.fd;
    auto status =
        scheduler_
            ->install_reserved_descriptor(resources(), pending.slot, pending.description, pending.flags & o_CLOEXEC);
    return status ? Result<Fd>{fd} : Result<Fd>{status};
}

Result<usize> PosixService::pread(Fd fd, std::span<std::byte> out, usize offset)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    return pread(*entry, out, offset);
}

Result<usize> PosixService::pread(const FileDescriptor& entry, std::span<std::byte> out, usize offset)
{
    const auto handle = entry.native_shared_file ? entry.native_shared_file : vfs_->shm_file(entry.node);
    if (handle)
    {
        if (!entry.readable)
        {
            return Status::bad_descriptor("shared file descriptor is not readable");
        }
        auto* service = scheduler_->shared_memory_files();
        return service ? fs::notify::transferred(entry, fs::notify::access, service->read(handle, offset, out))
                       : Result<usize>{Status::not_initialized("shared file owner is unavailable")};
    }
    if (entry.pty_endpoint || !entry.node || entry.pipe != sched::invalid_description || entry.input_console
        || entry.console)
    {
        return Status::not_seekable("file descriptor is not seekable");
    }
    if (!entry.readable)
    {
        return Status::bad_descriptor("file descriptor is not readable");
    }
    auto count = entry.node->read_positioned(offset, out);
    return count ? fs::notify::transferred(entry, fs::notify::access, count.value()) : count;
}

Result<usize> PosixService::pwrite(Fd fd, std::span<const std::byte> in, usize offset)
{
    return pwrite_with_policy<PositionedWritePolicy::native>(fd, in, offset);
}

bool PosixService::positioned_append(const FileDescriptor& entry)
{
    const sched::DescriptionPositionGuard position(scheduler_->position_lock(&entry));
    return (entry.flags & o_APPEND) != 0;
}

template <PositionedWritePolicy Policy>
Result<usize> PosixService::pwrite_with_policy(Fd fd, std::span<const std::byte> in, usize offset, u64 maximum_offset)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    const bool append = Policy == PositionedWritePolicy::linux_append && positioned_append(*entry);
    const FileWriteGuard writer(entry);
    if (!writer.status())
    {
        return writer.status();
    }
    return pwrite_held<Policy>(*entry, in, offset, maximum_offset, append);
}

template <PositionedWritePolicy Policy>
Result<usize> PosixService::pwrite_held(
    const FileDescriptor& entry,
    std::span<const std::byte> in,
    usize offset,
    u64 maximum_offset,
    bool append
)
{
    if (!writer_gate(entry).owned_by_current_cpu())
    {
        return Status::denied("positioned write without file lock");
    }
    if (entry.native_shared_file)
    {
        if (!entry.writable)
        {
            return Status::bad_descriptor("shared file descriptor is not writable");
        }
        auto* service = scheduler_->shared_memory_files();
        if (!service)
        {
            return Status::not_initialized("shared file owner is unavailable");
        }
        if (in.empty())
        {
            return usize{0};
        }
        if (auto status = service->check_write(entry.native_shared_file, in.size()); !status)
        {
            return status;
        }
        if constexpr (Policy == PositionedWritePolicy::linux_append)
        {
            if (append)
            {
                auto appended = service->append(entry.native_shared_file, in, static_cast<usize>(maximum_offset));
                return appended ? Result<usize>{appended.value().count} : Result<usize>{appended.status()};
            }
            if (offset > maximum_offset || in.size() > maximum_offset - offset)
            {
                return Status::overflow("positioned shared file write exceeds native offset capacity");
            }
        }
        return service->write(entry.native_shared_file, offset, in);
    }
    if (entry.pty_endpoint || !entry.node || entry.pipe != sched::invalid_description || entry.console
        || entry.input_console)
    {
        return Status::not_seekable("file descriptor is not seekable");
    }
    if (!entry.writable)
    {
        return Status::bad_descriptor("file descriptor is not writable");
    }
    if (in.empty())
    {
        return usize{0};
    }
    if constexpr (Policy == PositionedWritePolicy::linux_append)
    {
        if (append)
        {
            // Check the limit here and let the provider resolve EOF atomically.
            auto metadata = entry.node->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            offset = metadata.value().size;
            if (offset > maximum_offset || in.size() > maximum_offset - offset)
            {
                return Status::overflow("positioned write exceeds native offset capacity");
            }
            return fs::notify::transferred(entry, fs::notify::modify, entry.node->write_some(offset, in, true));
        }
        if (offset > maximum_offset || in.size() > maximum_offset - offset)
        {
            return Status::overflow("positioned write exceeds native offset capacity");
        }
    }
    if (in.size() > ~usize{0} - offset)
    {
        return Status::overflow("positioned write offset overflow");
    }
    return fs::notify::transferred(entry, fs::notify::modify, entry.node->write_some(offset, in, false));
}

template Result<usize> PosixService::pwrite_held<
    PositionedWritePolicy::native>(const sched::OpenFileDescription&, std::span<const std::byte>, usize, u64, bool);
template Result<usize> PosixService::pwrite_held<PositionedWritePolicy::linux_append>(
    const sched::OpenFileDescription&,
    std::span<const std::byte>,
    usize,
    u64,
    bool
);

template Result<usize> PosixService::pwrite_with_policy<PositionedWritePolicy::native>(
    Fd,
    std::span<const std::byte>,
    usize,
    u64
);
template Result<usize> PosixService::pwrite_with_policy<PositionedWritePolicy::linux_append>(
    Fd,
    std::span<const std::byte>,
    usize,
    u64
);

Result<usize> PosixService::readv(Fd fd, std::span<const IoVector> vectors)
{
    const auto pinned = pin(fd);
    const FileBinding binding(*this, fd, &pinned);
    const auto* stream = pinned.get();
    if (stream && stream->used && stream->readable
        && (stream->unix_datagram || stream->unix_write_pipe != sched::invalid_description))
    {
        // One stream consumption preserves the first ancillary-record boundary
        // even when it falls exactly at an iovec boundary.
        std::array<std::byte, sched::pipe_capacity> gathered{};
        usize requested{};
        for (const auto& vector : vectors)
        {
            if (!vector.base && vector.length)
            {
                return Status::invalid_argument("readv buffer is null");
            }
            const auto room = gathered.size() - requested;
            requested += vector.length < room ? vector.length : room;
        }
        auto result = read(fd, {gathered.data(), requested});
        if (!result)
        {
            return result.status();
        }
        usize copied{};
        for (const auto& vector : vectors)
        {
            const auto remaining = result.value() - copied;
            const auto count = vector.length < remaining ? vector.length : remaining;
            auto* output = reinterpret_cast<std::byte*>(vector.base);
            bulk::copy(output, gathered.data() + copied, count);
            copied += count;
            if (copied == result.value())
            {
                break;
            }
        }
        return result;
    }
    const auto* shared = pinned.get();
    if (shared && shared->used && shared->native_shared_file)
    {
        std::array<std::byte, sched::pipe_capacity> gathered{};
        usize requested{};
        for (const auto& vector : vectors)
        {
            if (!vector.base && vector.length)
            {
                return Status::invalid_argument("shared file readv buffer is null");
            }
            if (vector.length > ~uptr{0} - vector.base)
            {
                return Status::overflow("shared file readv buffer range wraps");
            }
            const auto room = gathered.size() - requested;
            requested += vector.length < room ? vector.length : room;
        }
        auto result = read(fd, {gathered.data(), requested});
        if (!result)
        {
            return result.status();
        }
        usize position{};
        for (const auto& vector : vectors)
        {
            const auto remaining = result.value() - position;
            const auto count = vector.length < remaining ? vector.length : remaining;
            auto* output = reinterpret_cast<std::byte*>(vector.base);
            bulk::copy(output, gathered.data() + position, count);
            position += count;
            if (position == result.value())
            {
                break;
            }
        }
        return result;
    }
    usize total = 0;
    for (const auto& vector : vectors)
    {
        if (vector.base == 0 && vector.length != 0)
        {
            return total == 0 ? Result<usize>{Status::invalid_argument("readv buffer is null")} : Result<usize>{total};
        }
        const auto output = std::span<std::byte>{reinterpret_cast<std::byte*>(vector.base), vector.length};
        const auto* entry = pinned.get();
        // Once a vector has made progress, returning a short read must not
        // leave the caller blocked while reporting a positive byte count.
        auto result = total && entry && entry->readable && entry->pipe != sched::invalid_description
                          ? scheduler_->read_pipe(entry->pipe, output, true)
                          : read(fd, output);
        if (!result)
        {
            return total == 0 ? result : Result<usize>{total};
        }
        total += result.value();
        if (result.value() != vector.length)
        {
            break;
        }
    }
    return total;
}

Result<usize> PosixService::writev(Fd fd, std::span<const IoVector> vectors)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    const FileBinding binding(*this, fd, &pinned);
    auto* entry = pinned.get();
    if (entry && entry->used && entry->native_shared_file)
    {
        std::array<std::byte, sched::pipe_capacity> gathered{};
        usize requested{};
        for (const auto& vector : vectors)
        {
            if (!vector.base && vector.length)
            {
                return Status::invalid_argument("shared file writev buffer is null");
            }
            if (vector.length > ~uptr{0} - vector.base)
            {
                return Status::overflow("shared file writev buffer range wraps");
            }
            const auto room = gathered.size() - requested;
            requested += vector.length < room ? vector.length : room;
        }
        auto* service = scheduler_->shared_memory_files();
        if (!service)
        {
            return Status::not_initialized("shared file owner is unavailable");
        }
        if (auto status = service->check_write(entry->native_shared_file, requested); !status)
        {
            return status;
        }
        usize position{};
        for (const auto& vector : vectors)
        {
            const auto remaining = requested - position;
            const auto count = vector.length < remaining ? vector.length : remaining;
            const auto* input = reinterpret_cast<const std::byte*>(vector.base);
            bulk::copy(gathered.data() + position, input, count);
            position += count;
            if (position == requested)
            {
                break;
            }
        }
        return write(fd, {gathered.data(), requested});
    }
    if (entry && entry->used && entry->writable && entry->pipe != sched::invalid_description)
    {
        // PIPE_BUF atomicity covers the entire vector, not each element.
        // One extra byte distinguishes a large, partially writable request.
        std::array<std::byte, sched::pipe_capacity + 1> gathered{};
        usize size = 0;
        for (const auto& vector : vectors)
        {
            if (!vector.base && vector.length)
            {
                return Status::invalid_argument("writev buffer is null");
            }
            const auto remaining = gathered.size() - size;
            const auto count = vector.length < remaining ? vector.length : remaining;
            const auto* source = reinterpret_cast<const std::byte*>(vector.base);
            bulk::copy(gathered.data() + size, source, count);
            size += count;
        }
        return write(fd, {gathered.data(), size});
    }
    auto* lock = file_position_lock(entry, true);
    const sched::DescriptionPositionGuard position(lock);
    const FileWriteGuard writer(lock ? entry : nullptr);
    if (!writer.status())
    {
        return writer.status();
    }
    usize total = 0;
    for (const auto& vector : vectors)
    {
        if (vector.base == 0 && vector.length != 0)
        {
            return total == 0 ? Result<usize>{Status::invalid_argument("writev buffer is null")} : Result<usize>{total};
        }
        const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(vector.base), vector.length};
        auto result = lock ? write_held(*entry, bytes) : write(fd, bytes);
        if (!result)
        {
            return total == 0 ? result : Result<usize>{total};
        }
        total += result.value();
        if (result.value() != vector.length)
        {
            break;
        }
    }
    return total;
}

Status PosixService::fallocate(Fd fd, u32 mode, i64 offset, i64 length)
{
    auto file = pin(fd);
    if (!file || !file->writable)
    {
        return Status::bad_descriptor("allocation requires write access");
    }
    if (offset < 0 || length <= 0)
    {
        return Status::invalid_argument("invalid allocation range");
    }
    constexpr u32 keep = 1, punch = 2, zero = 16;
    if ((mode & punch) && (mode & zero))
    {
        return Status::invalid_argument("conflicting allocation modes");
    }
    if ((mode & ~(keep | punch | zero)) || ((mode & punch) && !(mode & keep)))
    {
        return Status::unsupported("unsupported allocation mode");
    }
    if (file->pipe != sched::invalid_description)
    {
        return Status::not_seekable("pipe has no storage");
    }
    const u64 end = static_cast<u64>(offset) + length;
    if (end > ~usize{0} || end > 0x7fffffffffffffffULL)
    {
        return Status::overflow("file range overflow");
    }
    const auto handle = file->native_shared_file ? file->native_shared_file : vfs_->shm_file(file->node);
    if (handle)
    {
        auto* service = scheduler_->shared_memory_files();
        if (mode & zero)
        {
            return Status::unsupported("no unwritten shared extents");
        }
        if (service && (mode & punch))
        {
            return service->punch(handle, offset, end);
        }
        return service ? service->allocate_to(handle, end, mode, offset)
                       : Status::unsupported("missing shared file service");
    }
    if (!file->node)
    {
        return Status::unsupported("no file storage");
    }
    if (!file->node->ram_node())
    {
        return file->node->allocate_range(static_cast<usize>(offset), static_cast<usize>(end), mode);
    }
    // Punching beyond the backing buffer cannot expose or reserve any bytes.
    const usize stop = (mode & punch) && end > fs::max_file_data ? fs::max_file_data : static_cast<usize>(end);
    return vfs_
        ->allocate_ram(file->node, stop, mode & keep, mode & (punch | zero) ? static_cast<usize>(offset) : ~usize{0});
}

Result<usize> PosixService::seek(Fd fd, i64 offset, SeekWhence whence)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (entry && entry->used && entry->pty_endpoint)
    {
        return Status::not_seekable("raw PTY descriptions are not seekable");
    }
    if (entry == nullptr || !entry->used || entry->console || entry->input_console
        || entry->pipe != sched::invalid_description)
    {
        return Status::invalid_argument("file descriptor is not seekable");
    }
    if (!entry->node && !entry->native_shared_file)
    {
        return Status::invalid_argument("file descriptor has no backing node");
    }
    // The base (current offset or end of file) and the new offset, together.
    sched::DescriptionPositionGuard position(scheduler_->position_lock(entry));
    i64 base = 0;
    switch (whence)
    {
        case SeekWhence::set:
            base = 0;
            break;
        case SeekWhence::current:
            base = static_cast<i64>(entry->offset);
            break;
        case SeekWhence::end:
        {
            usize size{};
            if (entry->native_shared_file)
            {
                auto* service = scheduler_->shared_memory_files();
                if (!service)
                {
                    return Status::not_initialized("shared file owner is unavailable");
                }
                auto metadata = service->info(entry->native_shared_file);
                if (!metadata)
                {
                    return metadata.status();
                }
                size = metadata.value().size;
            }
            else
            {
                auto metadata = entry->node->query_metadata();
                if (!metadata)
                {
                    return metadata.status();
                }
                size = metadata.value().size;
            }
            if (!std::in_range<i64>(size))
            {
                return Status::overflow("file size exceeds seek range");
            }
            base = static_cast<i64>(size);
            break;
        }
        default:
            return Status::invalid_argument("invalid seek origin");
    }
    if (offset > 0 && base > __INT64_MAX__ - offset)
    {
        return Status::overflow("seek offset overflow");
    }
    const i64 next = base + offset;
    if (next < 0)
    {
        return Status::invalid_argument("negative seek offset");
    }
    if (static_cast<u64>(next) > static_cast<u64>(__INTPTR_MAX__))
    {
        return Status::overflow("seek offset exceeds native off_t");
    }
    entry->set_position(static_cast<usize>(next));
    return entry->offset;
}

Result<i64> PosixService::fcntl(Fd fd, u32 command, u64 argument)
{
    // Pinned across the provider call: a sibling's close cannot retire it (spec 3.6).
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (entry == nullptr || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    switch (command)
    {
        case f_ADD_SEALS:
        case f_GET_SEALS:
        {
            const auto handle = entry->native_shared_file ? entry->native_shared_file : vfs_->shm_file(entry->node);
            if (!handle)
            {
                return Status::unsupported("seals require a shared file provider");
            }
            auto* service = scheduler_->shared_memory_files();
            if (!service)
            {
                return Status::not_initialized("shared file owner is unavailable");
            }
            if (command == f_GET_SEALS)
            {
                auto metadata = service->info(handle);
                return metadata ? Result<i64>{static_cast<i64>(metadata.value().seals)}
                                : Result<i64>{metadata.status()};
            }
            if (!entry->writable)
            {
                return Status::permission("shared file seals require write authority");
            }
            if (argument > ~u32{0})
            {
                return Status::invalid_argument("shared file seal argument exceeds its word width");
            }
            auto status = service->add_seals(handle, static_cast<u32>(argument));
            return status ? Result<i64>{i64{0}} : Result<i64>{status};
        }
        case f_DUPFD:
        {
            auto duplicated = duplicate(fd, static_cast<Fd>(argument));
            return duplicated ? Result<i64>{static_cast<i64>(duplicated.value())} : Result<i64>{duplicated.status()};
        }
        case f_GETFD:
        case f_SETFD:
        {
            // The slot's flag, under the files lock (the slot itself may have
            // been closed since the pin).
            auto& owned = resources();
            const sched::FilesLock::Lock::Guard files(owned.files_lock.lock());
            if (command == f_SETFD)
            {
                auto status = owned.files.set_close_on_exec(fd, (argument & fd_CLOEXEC) != 0);
                return status ? Result<i64>{0} : Result<i64>{status};
            }
            const auto* slot = owned.files.entry(fd);
            if (!slot || !slot->used)
            {
                return Status::bad_descriptor("bad file descriptor");
            }
            return slot->close_on_exec ? fd_CLOEXEC : 0;
        }
        case f_GETFL:
        {
            return entry->flags.snapshot();
        }
        case f_SETFL:
        {
            if (entry->native_udp_handle && (static_cast<u32>(argument) & o_APPEND))
            {
                return Status::unsupported("native UDP does not support append status");
            }
            // Keep append changes serialized with position-dependent writes.
            const sched::DescriptionPositionGuard position(scheduler_->position_lock(entry));
            entry->flags.update(o_APPEND | o_NONBLOCK, static_cast<u32>(argument));
            if (entry->native_udp_handle)
            {
                scheduler_->request_wait_review(sched::SchedulerState::review_udp);
            }
            return 0;
        }
        default:
            return Status::unsupported("fcntl command is not implemented");
    }
}

Result<i64> PosixService::ioctl(Fd fd, u64, u64)
{
    const auto pinned = pin(fd);
    const auto* entry = pinned.get();
    if (entry == nullptr || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    // Raw generic requests never dereference caller pointers. User adapters
    // marshal the bounded terminal controls through the scalar seam below.
    return Status::not_terminal("ioctl request is not implemented for this descriptor");
}

Result<sched::TerminalSubject> PosixService::terminal_descriptor(Fd fd) const
{
    const auto* slot = resources().files.entry(fd);
    if (!scheduler_ || !slot || !slot->used)
    {
        return Status::bad_descriptor("bad terminal descriptor");
    }
    return scheduler_->terminal_subject(slot->description);
}

Status PosixService::terminal_check(const sched::TerminalSubject& subject, sched::ConsoleControlOperation operation)
{
    return scheduler_->terminal_check(subject, operation);
}

Result<sched::TerminalReply> PosixService::terminal_control(
    const sched::TerminalSubject& subject,
    const sched::TerminalRequest& request
)
{
    return scheduler_->terminal_control(subject, request);
}

// The device node a terminal description was opened from (the console for
// the boot stdio). The inode, device and timestamps need the attached device
// filesystem to be mounted; without it the attribute-free status remains.
FileStatus PosixService::terminal_file_status(const sched::TerminalStatus& terminal) const
{
    FileStatus status{
        .type = fs::NodeType::device,
        .size = 0,
        .mode = fs::mode_for(fs::NodeType::device, terminal.mode),
        .uid = terminal.uid,
        .gid = terminal.gid,
        .link_count = 1,
        .block_size = fs::metadata_block_size,
        .blocks = 0
    };
    const auto* terminals = vfs_->terminal_namespace();
    auto device = terminals ? vfs_->filesystem_device(terminals->provider())
                            : Result<fs::FilesystemDevice>{Status::not_found("no terminal namespace")};
    if (!device)
    {
        return status;
    }
    auto& attributes = status.attributes;
    attributes.inode = terminal.inode;
    attributes.device = device.value();
    attributes.special = terminal.rdev;
    for (auto* time : {&attributes.access, &attributes.modification, &attributes.change})
    {
        *time = {.seconds = 0, .nanoseconds = 0, .source = fs::TimestampSource::kernel_fixed};
    }
    for (const auto field :
         {fs::Attribute::inode,
          fs::Attribute::device,
          fs::Attribute::special_device,
          fs::Attribute::blocks512,
          fs::Attribute::access_time,
          fs::Attribute::modification_time,
          fs::Attribute::change_time})
    {
        attributes.mark(field);
    }
    return status;
}

Result<FileStatus> PosixService::fstat(Fd fd) const
{
    // Pinned across the provider and service queries below.
    return fstat(pin(fd));
}

Result<FileStatus> PosixService::fstat(const sched::PinnedDescription& pinned) const
{
    const auto* entry = pinned.get();
    if (entry == nullptr || !entry->used)
    {
        return Status::bad_descriptor("bad file descriptor");
    }
    if (auto terminal = scheduler_->terminal_status(pinned.id()); terminal)
    {
        return terminal_file_status(terminal.value());
    }
    if (entry->pty_endpoint)
    {
        return FileStatus{
            .type = fs::NodeType::device,
            .mode = fs::mode_character_device | 0600u,
            .link_count = 1,
            .block_size = fs::metadata_block_size
        };
    }
    if (entry->native_shared_file)
    {
        auto* service = scheduler_->shared_memory_files();
        if (!service)
        {
            return Status::not_initialized("shared file owner is unavailable");
        }
        auto metadata = service->info(entry->native_shared_file);
        if (!metadata)
        {
            return metadata.status();
        }
        fs::FileAttributes attributes{};
        attributes.inode = metadata.value().inode;
        attributes.mark(fs::Attribute::inode);
        attributes.mark(fs::Attribute::blocks512);
        return FileStatus{
            .type = fs::NodeType::regular,
            .size = metadata.value().size,
            .mode = fs::mode_for(fs::NodeType::regular, 0600u),
            .uid = metadata.value().uid,
            .gid = metadata.value().gid,
            .link_count = 0,
            .block_size = user::native::SharedMemoryFiles::page_size,
            .blocks = metadata.value().allocated * (user::native::SharedMemoryFiles::page_size / 512),
            .attributes = attributes,
            .provider = FileStatusProvider::volatile_shared_file
        };
    }
    // Linux's sockfs: mode 0777 and an inode of its own for every socket. The
    // open description is the socket here, so its slot tells sockets apart, and
    // dup and fork keep the number.
    if (scheduler_->is_unix_socket(pinned.id()) || entry->unix_write_pipe != sched::invalid_description
        || entry->route.socket || entry->native_udp_handle || entry->native_tcp_handle)
    {
        fs::FileAttributes attributes{};
        attributes.inode = sched::socket_inode_base + pinned.id();
        attributes.mark(fs::Attribute::inode);
        return FileStatus{
            .type = fs::NodeType::socket,
            .size = 0,
            .mode = fs::mode_socket | 0777u,
            .uid = 0,
            .gid = 0,
            .link_count = 1,
            .block_size = fs::metadata_block_size,
            .attributes = attributes,
            .provider = FileStatusProvider::anonymous_socket
        };
    }
    if (!entry->node && entry->pipe != sched::invalid_description)
    {
        const auto info = scheduler_->pipe_readiness(entry->pipe);
        if (!info)
        {
            return info.status();
        }
        fs::FileAttributes attributes{};
        attributes.inode = info.value().inode;
        attributes.mark(fs::Attribute::inode);
        attributes.mark(fs::Attribute::blocks512);
        return FileStatus{
            .type = fs::NodeType::device,
            .mode = fs::mode_fifo | 0600u,
            .uid = info.value().uid,
            .gid = info.value().gid,
            .block_size = sched::pipe_capacity,
            .attributes = attributes,
            .provider = FileStatusProvider::anonymous_pipe
        };
    }
    if (entry->desktop.kind == sched::DesktopKind::mqueue)
    {
        const sched::mqueue::Lock::Guard hold(sched::mqueue::lock);
        auto* q = sched::mqueue::find(entry->desktop);
        if (!q)
        {
            return Status::bad_descriptor("missing queue");
        }
        fs::FileAttributes attributes{};
        attributes.inode = q->handle.generation;
        attributes.mark(fs::Attribute::inode);
        attributes.mark(fs::Attribute::blocks512);
        return FileStatus{
            .type = fs::NodeType::regular,
            .size = 80,
            .mode = fs::mode_for(fs::NodeType::regular, q->mode),
            .uid = q->uid,
            .gid = q->gid,
            .link_count = q->name.size() ? 1u : 0u,
            .block_size = fs::metadata_block_size,
            .attributes = attributes,
            .provider = FileStatusProvider::mqueue
        };
    }
    // An anonymous module file (module-files.md row 14) answers as Linux's
    // anon_inode files (a dma-buf, a sync_file): no file type bits, mode
    // 0600, root-owned, one inode shared by every such file, size 0. So do
    // epoll instances, eventfd counters, timers and signal descriptors.
    if ((entry->module_file || entry->desktop) && entry->node == nullptr)
    {
        fs::FileAttributes attributes{};
        attributes.inode = fs::anonymous_module_file_inode;
        attributes.mark(fs::Attribute::inode);
        return FileStatus{
            .type = fs::NodeType::regular,
            .size = 0,
            .mode = 0600u,
            .uid = 0,
            .gid = 0,
            .link_count = 1,
            .block_size = fs::metadata_block_size,
            .attributes = attributes,
            .provider = FileStatusProvider::anonymous_inode
        };
    }
    if (entry->node == nullptr)
    {
        return Status::invalid_argument("file descriptor has no backing node");
    }
    auto queried = vfs_->query_metadata(*entry->node);
    if (!queried)
    {
        return queried.status();
    }
    const auto metadata = queried.value();
    return FileStatus{
        .type = metadata.type,
        .size = metadata.size,
        .mode = metadata.mode,
        .uid = metadata.uid,
        .gid = metadata.gid,
        .link_count = metadata.link_count,
        .block_size = metadata.block_size,
        .blocks = metadata.blocks,
        .attributes = metadata.attributes,
        .mount_id = entry->mount_id,
    };
}

} // namespace ok::posix
