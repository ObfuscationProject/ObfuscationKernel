#include "../fs/inotify.hpp"
#include "ok/fs/mode_policy.hpp"
#include "ok/posix/posix.hpp"

namespace ok::posix
{
namespace
{

inline constexpr u32 at_REMOVEDIR = 0x0200;
inline constexpr u32 rename_NOREPLACE = 1;

void attributes(fs::Node& node, fs::notify::PathAlias& alias)
{
    if (!fs::notify::watches.load(std::memory_order_acquire))
    {
        return;
    }
    if (!alias.self.filesystem)
    {
        auto metadata = node.query_metadata();
        if (!metadata)
        {
            return;
        }
        alias.self = fs::notify::identify(node, metadata.value());
        alias.directory = metadata.value().type == fs::NodeType::directory;
    }
    fs::notify::report(alias, fs::notify::attrib);
}

FileStatus file_status(const fs::Metadata& metadata, usize mount_id)
{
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
        .mount_id = mount_id,
    };
}

usize align_up(usize value, usize alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

u8 dirent_type(fs::NodeType type)
{
    switch (type)
    {
        case fs::NodeType::directory:
            return 4;
        case fs::NodeType::regular:
            return 8;
        case fs::NodeType::device:
            return 2;
        case fs::NodeType::fifo:
            return 1;
        case fs::NodeType::socket:
            return 12;
        case fs::NodeType::symlink:
            return 10;
    }
    return 0;
}

template <typename T>
void write_native(std::span<std::byte> out, usize offset, T value)
{
    const auto* bytes = reinterpret_cast<const std::byte*>(&value);
    for (usize i = 0; i < sizeof(value); ++i)
    {
        out[offset + i] = bytes[i];
    }
}

} // namespace

Status PosixService::mkdir(std::string_view path, u32 mode)
{
    return mkdirat(at_FDCWD, path, mode);
}

Status PosixService::mkfifoat(Fd dirfd, std::string_view path, u32 mode)
{
    return mknodat(dirfd, path, fs::mode_fifo | (mode & fs::mode_permission_mask));
}

Status PosixService::mknodat(Fd dirfd, std::string_view path, u32 mode)
{
    const auto type = mode & fs::mode_type_mask;
    if (type && type != fs::mode_regular && type != fs::mode_fifo)
    {
        return Status::unsupported("unsupported node type");
    }
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    return vfs_->create(
        context.value(),
        path,
        type == fs::mode_fifo ? fs::NodeType::fifo : fs::NodeType::regular,
        mode & fs::mode_permission_mask & ~resources().file_mode_mask,
        context.value().credentials.uid,
        context.value().credentials.gid
    );
}

Status PosixService::mkdirat(Fd dirfd, std::string_view path, u32 mode)
{
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    return vfs_->create(
        context.value(),
        path,
        fs::NodeType::directory,
        mode & ~resources().file_mode_mask,
        context.value().credentials.uid,
        context.value().credentials.gid
    );
}

Status PosixService::symlinkat(std::string_view target, Fd dirfd, std::string_view path)
{
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    return vfs_->create(
        context.value(),
        path,
        fs::NodeType::symlink,
        0777u,
        context.value().credentials.uid,
        context.value().credentials.gid,
        target
    );
}

Result<usize> PosixService::readlinkat(Fd dirfd, std::string_view path, std::span<std::byte> out)
{
    if (out.empty())
    {
        return Status::invalid_argument("empty readlink buffer");
    }
    auto resolved = [&]() -> Result<fs::PathReference>
    {
        if (!path.empty() || dirfd == at_FDCWD)
        {
            return resolve_node(dirfd, path, fs::FinalComponent::no_follow);
        }
        const auto file = pin(dirfd);
        if (!file)
        {
            return Status::bad_descriptor("readlink descriptor closed");
        }
        if (!file->node)
        {
            return Status::not_found("no symlink");
        }
        return fs::PathReference::retain({file->node, file->mount_id});
    }();
    if (!resolved)
    {
        return resolved.status();
    }
    if (auto* node = resolved.value().node(); node->ram_node())
    {
        // RAM checks the type and bounds before copying and cannot fail afterwards.
        auto read = node->read_link(out);
        const auto released = resolved.value().release();
        return read && !released ? Result<usize>{released} : read;
    }
    auto metadata = resolved.value().node()->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != fs::NodeType::symlink)
    {
        return Status::invalid_argument("path is not a symlink");
    }
    PathString target;
    auto bytes = target.resize_for_write(out.size() < path_capacity ? out.size() : path_capacity - 1);
    if (!bytes)
    {
        return bytes.status();
    }
    auto read = resolved.value().node()->read_link(bytes.value());
    if (!read)
    {
        return read.status();
    }
    if (read.value() > bytes.value().size())
    {
        return Status::io_error("readlink provider exceeded output capacity");
    }
    if (auto status = resolved.value().release(); !status)
    {
        return status;
    }
    for (usize i = 0; i < read.value(); ++i)
    {
        out[i] = bytes.value()[i];
    }
    return read.value();
}

Status PosixService::link(std::string_view oldpath, std::string_view newpath)
{
    return linkat(at_FDCWD, oldpath, at_FDCWD, newpath);
}

Status PosixService::linkat(Fd olddirfd, std::string_view oldpath, Fd newdirfd, std::string_view newpath, u32 flags)
{
    if (flags & ~(at_SYMLINK_FOLLOW | at_EMPTY_PATH))
    {
        return Status::invalid_argument("unsupported linkat flags");
    }
    if (oldpath.empty())
    {
        if (!(flags & at_EMPTY_PATH))
        {
            return Status::not_found("empty hard link source");
        }
        if (olddirfd == at_FDCWD)
        {
            return Status::permission("directories cannot be hard linked");
        }
        auto pinned = pin(olddirfd);
        if (!pinned || !pinned->used)
        {
            return Status::bad_descriptor("bad hard link source");
        }
        if (!pinned->node)
        {
            return Status::cross_device("descriptor has no filesystem node");
        }
        auto info = pinned->node->query_metadata();
        if (!info)
        {
            return info.status();
        }
        if (!info.value().link_count || (euid() && euid() != info.value().uid))
        {
            return Status::not_found("inaccessible hard link source");
        }
        auto target = path_context(newdirfd, newpath);
        if (!target)
        {
            return target.status();
        }
        const fs::ResolveContext held{
            .start = {pinned->node, pinned->mount_id},
            .credentials = credentials(),
            .check_search = true
        };
        return vfs_->link(held, {}, target.value(), newpath);
    }
    auto source = path_context(olddirfd, oldpath);
    if (!source)
    {
        return source.status();
    }
    auto target = path_context(newdirfd, newpath);
    if (!target)
    {
        return target.status();
    }
    const auto policy = flags & at_SYMLINK_FOLLOW ? fs::FinalComponent::follow : fs::FinalComponent::no_follow;
    return vfs_->link(source.value(), oldpath, target.value(), newpath, policy);
}

Status PosixService::rename(std::string_view oldpath, std::string_view newpath)
{
    return renameat(at_FDCWD, oldpath, at_FDCWD, newpath);
}

Status PosixService::renameat(Fd olddirfd, std::string_view oldpath, Fd newdirfd, std::string_view newpath, u32 flags)
{
    if (flags & ~rename_NOREPLACE)
    {
        return Status::invalid_argument("unsupported rename flags");
    }
    auto source = path_context(olddirfd, oldpath);
    if (!source)
    {
        return source.status();
    }
    auto target = path_context(newdirfd, newpath);
    if (!target)
    {
        return target.status();
    }
    return vfs_->rename(source.value(), oldpath, target.value(), newpath, (flags & rename_NOREPLACE) != 0);
}

Status PosixService::unlink(std::string_view path)
{
    return unlinkat(at_FDCWD, path);
}

Status PosixService::unlinkat(Fd dirfd, std::string_view path, u32 flags)
{
    if (flags & ~at_REMOVEDIR)
    {
        return Status::invalid_argument("unsupported unlinkat flags");
    }
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    return vfs_->remove(context.value(), path, (flags & at_REMOVEDIR) != 0);
}

Status PosixService::rmdir(std::string_view path)
{
    return unlinkat(at_FDCWD, path, at_REMOVEDIR);
}

Status PosixService::chdir(std::string_view path)
{
    auto resolved = resolve_node(at_FDCWD, path);
    if (!resolved)
    {
        return resolved.status();
    }
    auto* node = resolved.value().node();
    auto metadata = node->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != fs::NodeType::directory)
    {
        return Status::not_directory("path is not a directory");
    }
    if (auto status = fs::require_access(metadata.value(), credentials(), fs::access_execute); !status.ok())
    {
        return status;
    }
    if (auto status = node->retain(); !status.ok())
    {
        return status;
    }
    const auto mount = resolved.value().handle().mount_id;
    auto saved = vfs_->directory_path(*node, mount);
    if (auto status = resolved.value().release(); !status.ok())
    {
        static_cast<void>(node->release());
        return status;
    }
    auto& owned = resources();
    fs::Node* previous{};
    {
        // The cwd fields change under the files lock; the old reference is
        // released after it.
        const sched::FilesLock::Lock::Guard files(owned.files_lock.lock());
        previous = owned.cwd_node;
        owned.cwd_node = node;
        owned.cwd_mount_id = mount;
        owned.cwd_path.clear();
        if (saved)
        {
            static_cast<void>(owned.cwd_path.assign(saved.value().view()));
        }
    }
    // Old cleanup consumes its pin even on failure; the new cwd already owns
    // its independent pin and cannot retain a dangling previous reference.
    return previous ? previous->release() : Status::success();
}

Result<PathString> PosixService::current_directory()
{
    auto held = cwd_context({});
    if (!held)
    {
        return held.status();
    }
    const auto start = held.value().start;
    if (!start.node)
    {
        return PathString{"/"};
    }
    return vfs_->directory_path(*start.node, start.mount_id);
}

Status PosixService::fchdir(Fd fd)
{
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (entry == nullptr || !entry->used || entry->node == nullptr)
    {
        return Status::bad_descriptor("bad directory file descriptor");
    }
    auto metadata = entry->node->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != fs::NodeType::directory)
    {
        return Status::not_directory("file descriptor is not a directory");
    }
    if (auto status = fs::require_access(metadata.value(), credentials(), fs::access_execute); !status.ok())
    {
        return status;
    }
    if (auto status = entry->node->retain(); !status.ok())
    {
        return status;
    }
    auto saved = vfs_->directory_path(*entry->node, entry->mount_id);
    auto& owned = resources();
    fs::Node* previous{};
    {
        const sched::FilesLock::Lock::Guard files(owned.files_lock.lock());
        previous = owned.cwd_node;
        owned.cwd_node = entry->node;
        owned.cwd_mount_id = entry->mount_id;
        owned.cwd_path.clear();
        if (saved)
        {
            static_cast<void>(owned.cwd_path.assign(saved.value().view()));
        }
        // A detached directory remains an object reference; getcwd may fail.
    }
    return previous ? previous->release() : Status::success();
}

Status PosixService::access(std::string_view path, u32 mode)
{
    return faccessat(at_FDCWD, path, mode);
}

Status PosixService::faccessat(Fd dirfd, std::string_view path, u32 mode, u32 flags)
{
    if (!initialized_ || !vfs_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if ((mode & ~(r_OK | w_OK | x_OK)) != 0)
    {
        return Status::invalid_argument("invalid access mode");
    }
    if (flags & ~(at_EACCESS | at_SYMLINK_NOFOLLOW | at_EMPTY_PATH))
    {
        return Status::invalid_argument("unsupported access flags");
    }
    const auto ids = user_credentials();
    const fs::Credentials selected = flags & at_EACCESS ? credentials() : fs::Credentials{ids.uid, ids.gid, groups()};
    const auto permitted = [&](const fs::Metadata& metadata)
    {
        // Root can bypass DAC, but a regular file still needs an execute bit.
        if (!selected.uid && metadata.type == fs::NodeType::regular && (mode & x_OK) && !(metadata.mode & 0111u))
        {
            return Status::denied("regular file has no execute permission");
        }
        return fs::require_access(metadata, selected, mode);
    };
    if (path.empty() && (flags & at_EMPTY_PATH))
    {
        if (dirfd != at_FDCWD)
        {
            const auto pinned = pin(dirfd);
            const auto* entry = pinned.get();
            if (!entry || !entry->used)
            {
                return Status::bad_descriptor("bad access descriptor");
            }
            // Special descriptions do not yet carry qualified owner metadata.
            if (entry->pipe != sched::invalid_description || entry->native_udp_handle || entry->console
                || entry->input_console)
            {
                return mode ? Status::unsupported("special descriptor access metadata is unqualified")
                            : Status::success();
            }
            auto status = fstat(pinned);
            if (!status)
            {
                return status.status();
            }
            const auto& metadata = status.value();
            // Nor do sockets and anonymous inodes: their mode and owner are the
            // ones Linux shows, not a permission kept here.
            if (metadata.provider == FileStatusProvider::anonymous_socket
                || metadata.provider == FileStatusProvider::anonymous_inode)
            {
                return mode ? Status::unsupported("special descriptor access metadata is unqualified")
                            : Status::success();
            }
            return permitted(
                fs::Metadata{.type = metadata.type, .mode = metadata.mode, .uid = metadata.uid, .gid = metadata.gid}
            );
        }
        auto held = cwd_context();
        if (!held)
        {
            return held.status();
        }
        if (auto* cwd = held.value().start.node)
        {
            auto metadata = vfs_->query_metadata(*cwd);
            return metadata ? permitted(metadata.value()) : metadata.status();
        }
        path = "/";
    }
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    // Path search and final DAC must observe the same captured ID pair.
    context.value().credentials = selected;
    auto resolved = vfs_->resolve(
        context.value(),
        path,
        flags & at_SYMLINK_NOFOLLOW ? fs::FinalComponent::no_follow : fs::FinalComponent::follow
    );
    if (!resolved)
    {
        return resolved.status();
    }
    auto metadata = vfs_->query_metadata(*resolved.value().node());
    const auto released = resolved.value().release();
    if (!metadata)
    {
        return metadata.status();
    }
    if (!released)
    {
        return released;
    }
    return permitted(metadata.value());
}

Status PosixService::chmod(std::string_view path, u32 mode)
{
    fs::notify::PathName alias;
    auto resolved = resolve_node(at_FDCWD, path, fs::FinalComponent::follow, &alias);
    if (!resolved)
    {
        return resolved.status();
    }
    auto* node = resolved.value().node();
    auto metadata = node->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    const auto decision = fs::mode_change_policy(metadata.value().uid, metadata.value().gid, mode, user_credentials());
    if (!decision.authorized)
    {
        return Status::permission("only the owner can chmod a filesystem node");
    }
    if (auto status = node->chmod(decision.permissions); !status.ok())
    {
        return status;
    }
    attributes(*resolved.value().node(), alias);
    return resolved.value().release();
}

fs::ModeChangeResult PosixService::change_mode_fd(Fd fd, u32 mode)
{
    if (!initialized_ || !vfs_)
    {
        return fs::ModeChangeResult::failure(Status::not_initialized("POSIX service not initialized"));
    }
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return fs::ModeChangeResult::failure(Status::bad_descriptor("bad mode-change descriptor"));
    }
    if (const auto pts = scheduler_->pts_node(pinned.id()); pts)
    {
        return fs::ModeChangeResult::failure(scheduler_->change_pts_mode(pts.value(), mode, user_credentials()));
    }
    if (!entry->node)
    {
        return fs::ModeChangeResult::unavailable();
    }
    // The pin keeps the description, and so its node, across the call.
    auto result = entry->node->change_mode(mode, user_credentials());
    if (result.ok())
    {
        fs::notify::io(*entry, fs::notify::attrib);
    }
    return result;
}

fs::ModeChangeResult PosixService::change_mode_at(Fd dirfd, std::string_view path, u32 mode, u32 flags)
{
    if (!initialized_ || !vfs_)
    {
        return fs::ModeChangeResult::failure(Status::not_initialized("POSIX service not initialized"));
    }
    if (flags & ~(at_EMPTY_PATH | at_SYMLINK_NOFOLLOW))
    {
        return fs::ModeChangeResult::failure(Status::invalid_argument("unsupported mode-change flags"));
    }
    if (path.empty() && (flags & at_EMPTY_PATH))
    {
        if (dirfd != at_FDCWD)
        {
            return change_mode_fd(dirfd, mode);
        }
        // A held cwd remains the target after rename or namespace detachment.
        auto held = cwd_context();
        if (!held)
        {
            return fs::ModeChangeResult::failure(held.status());
        }
        if (auto* cwd = held.value().start.node)
        {
            auto result = cwd->change_mode(mode, user_credentials());
            if (result.ok())
            {
                fs::notify::PathName alias;
                vfs_->name_directory(held.value().start, alias);
                attributes(*cwd, alias);
            }
            return result;
        }
        path = "/";
    }
    fs::notify::PathName alias;
    auto resolved = resolve_node(
        dirfd,
        path,
        (flags & at_SYMLINK_NOFOLLOW) ? fs::FinalComponent::no_follow : fs::FinalComponent::follow,
        &alias
    );
    if (!resolved)
    {
        return resolved.status().code() == StatusCode::unsupported ? fs::ModeChangeResult::unavailable()
                                                                   : fs::ModeChangeResult::failure(resolved.status());
    }
    auto* node = resolved.value().node();
    const auto terminal = node->terminal_node();
    const auto result =
        terminal.kind == fs::TerminalNodeKind::pts_slave
            ? fs::ModeChangeResult::failure(scheduler_->change_pts_mode(terminal, mode, user_credentials()))
            : node->change_mode(mode, user_credentials());
    if (result.ok())
    {
        attributes(*node, alias);
    }
    const auto released = resolved.value().release();
    if (result.ok() && !released)
    {
        return fs::ModeChangeResult::failure(released);
    }
    return result;
}

fs::ModeChangeResult PosixService::change_owner_fd(Fd fd, u32 uid, u32 gid)
{
    if (!initialized_ || !vfs_)
    {
        return fs::ModeChangeResult::failure(Status::not_initialized("POSIX service not initialized"));
    }
    auto pinned = pin(fd);
    auto* entry = pinned.get();
    if (!entry || !entry->used)
    {
        return fs::ModeChangeResult::failure(Status::bad_descriptor("bad ownership-change descriptor"));
    }
    if (euid() != user::root_uid)
    {
        return fs::ModeChangeResult::failure(Status::permission("ownership change requires root"));
    }
    if (const auto pts = scheduler_->pts_node(pinned.id()); pts)
    {
        return fs::ModeChangeResult::failure(scheduler_->change_pts_owner(pts.value(), uid, gid, user_credentials()));
    }
    if (!entry->node)
    {
        return fs::ModeChangeResult::unavailable();
    }
    auto result = entry->node->change_owner(uid, gid, user_credentials());
    if (result.ok())
    {
        fs::notify::io(*entry, fs::notify::attrib);
    }
    return result;
}

fs::ModeChangeResult PosixService::change_owner_at(Fd dirfd, std::string_view path, u32 uid, u32 gid, u32 flags)
{
    if (!initialized_ || !vfs_)
    {
        return fs::ModeChangeResult::failure(Status::not_initialized("POSIX service not initialized"));
    }
    if (flags & ~(at_EMPTY_PATH | at_SYMLINK_NOFOLLOW))
    {
        return fs::ModeChangeResult::failure(Status::invalid_argument("unsupported ownership-change flags"));
    }
    if (path.empty() && (flags & at_EMPTY_PATH))
    {
        if (dirfd != at_FDCWD)
        {
            return change_owner_fd(dirfd, uid, gid);
        }
        auto held = cwd_context();
        if (!held)
        {
            return fs::ModeChangeResult::failure(held.status());
        }
        if (auto* cwd = held.value().start.node)
        {
            if (euid() != user::root_uid)
            {
                return fs::ModeChangeResult::failure(Status::permission("ownership change requires root"));
            }
            auto result = cwd->change_owner(uid, gid, user_credentials());
            if (result.ok())
            {
                fs::notify::PathName alias;
                vfs_->name_directory(held.value().start, alias);
                attributes(*cwd, alias);
            }
            return result;
        }
        path = "/";
    }
    fs::notify::PathName alias;
    auto resolved = resolve_node(
        dirfd,
        path,
        (flags & at_SYMLINK_NOFOLLOW) ? fs::FinalComponent::no_follow : fs::FinalComponent::follow,
        &alias
    );
    if (!resolved)
    {
        return resolved.status().code() == StatusCode::unsupported ? fs::ModeChangeResult::unavailable()
                                                                   : fs::ModeChangeResult::failure(resolved.status());
    }
    auto* node = resolved.value().node();
    const auto terminal = node->terminal_node();
    const auto result =
        euid() != user::root_uid ? fs::ModeChangeResult::failure(Status::permission("ownership change requires root"))
        : terminal.kind == fs::TerminalNodeKind::pts_slave
            ? fs::ModeChangeResult::failure(scheduler_->change_pts_owner(terminal, uid, gid, user_credentials()))
            : node->change_owner(uid, gid, user_credentials());
    if (result.ok())
    {
        attributes(*node, alias);
    }
    const auto released = resolved.value().release();
    if (result.ok() && !released)
    {
        return fs::ModeChangeResult::failure(released);
    }
    return result;
}

Status PosixService::utimensat(
    Fd dirfd,
    std::string_view path,
    fs::TimestampChange access,
    fs::TimestampChange modification,
    u32 flags
)
{
    if (!initialized_ || !vfs_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if (flags & ~(at_SYMLINK_NOFOLLOW | at_EMPTY_PATH))
    {
        return Status::invalid_argument("unsupported timestamp-change flags");
    }
    using Kind = fs::TimestampChange::Kind;
    if (access.kind == Kind::omit && modification.kind == Kind::omit)
    {
        return Status::success();
    }
    const auto apply = [&](fs::Node& node) -> Status
    {
        if ((access.kind == Kind::value && access.nanoseconds >= 1000000000u)
            || (modification.kind == Kind::value && modification.nanoseconds >= 1000000000u))
        {
            return Status::invalid_argument("invalid timestamp nanoseconds");
        }
        auto metadata = node.query_metadata();
        if (!metadata)
        {
            return metadata.status();
        }
        const bool owner = euid() == user::root_uid || euid() == metadata.value().uid;
        if (!owner)
        {
            if (access.kind != Kind::now || modification.kind != Kind::now)
            {
                return Status::permission("selective or explicit timestamps require the owner");
            }
            if (auto status = fs::require_access(metadata.value(), credentials(), fs::access_write); !status)
            {
                return status;
            }
        }
        return node.set_times(access, modification);
    };
    if (path.empty() && dirfd == at_FDCWD && (flags & at_EMPTY_PATH))
    {
        auto held = cwd_context();
        if (!held)
        {
            return held.status();
        }
        if (auto* cwd = held.value().start.node)
        {
            auto result = apply(*cwd);
            if (result)
            {
                fs::notify::PathName alias;
                vfs_->name_directory(held.value().start, alias);
                attributes(*cwd, alias);
            }
            return result;
        }
        path = "/";
    }
    if (path.empty())
    {
        auto pinned = pin(dirfd);
        auto* description = pinned.get();
        // A null pathname selects futimens. Only the empty-string form
        // with AT_EMPTY_PATH accepts an O_PATH description.
        if (!description || !description->used || !description->node
            || ((description->flags & o_PATH) && !(flags & at_EMPTY_PATH)))
        {
            return Status::bad_descriptor("timestamp change needs an open file");
        }
        auto status = apply(*description->node);
        if (status)
        {
            fs::notify::io(*description, fs::notify::attrib);
        }
        return status;
    }
    fs::notify::PathName alias;
    auto resolved = resolve_node(
        dirfd,
        path,
        (flags & at_SYMLINK_NOFOLLOW) ? fs::FinalComponent::no_follow : fs::FinalComponent::follow,
        &alias
    );
    if (!resolved)
    {
        return resolved.status();
    }
    const auto status = apply(*resolved.value().node());
    if (status)
    {
        attributes(*resolved.value().node(), alias);
    }
    const auto released = resolved.value().release();
    return status ? released : status;
}

Result<fs::FilesystemStatistics> PosixService::statfs(Fd dirfd, std::string_view path)
{
    if (!initialized_ || !vfs_)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if (path.empty())
    {
        auto pinned = pin(dirfd);
        auto* description = pinned.get();
        if (!description || !description->used || !description->node)
        {
            return Status::bad_descriptor("statfs needs an open file");
        }
        return description->node->filesystem_statistics();
    }
    auto resolved = resolve_node(dirfd, path, fs::FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    auto statistics = resolved.value().node()->filesystem_statistics();
    const auto released = resolved.value().release();
    if (statistics && !released)
    {
        return released;
    }
    return statistics;
}

Status PosixService::chown(std::string_view path, u32 uid, u32 gid)
{
    if (euid() != 0)
    {
        return Status::denied("only root can chown a filesystem node");
    }
    fs::notify::PathName alias;
    auto resolved = resolve_node(at_FDCWD, path, fs::FinalComponent::follow, &alias);
    if (!resolved)
    {
        return resolved.status();
    }
    if (auto status = resolved.value().node()->chown(uid, gid); !status.ok())
    {
        return status;
    }
    attributes(*resolved.value().node(), alias);
    return resolved.value().release();
}

Result<FileStatus> PosixService::stat(std::string_view path)
{
    return statat(at_FDCWD, path);
}

Result<FileStatus> PosixService::statat(Fd dirfd, std::string_view path, u32 flags)
{
    if (!initialized_ || vfs_ == nullptr)
    {
        return Status::not_initialized("POSIX service not initialized");
    }
    if (flags & ~(at_EMPTY_PATH | at_SYMLINK_NOFOLLOW))
    {
        return Status::invalid_argument("unsupported statat flags");
    }
    if (path.empty() && (flags & at_EMPTY_PATH) != 0)
    {
        if (dirfd != at_FDCWD)
        {
            return fstat(dirfd);
        }
        auto held = cwd_context();
        if (!held)
        {
            return held.status();
        }
        if (auto* cwd = held.value().start.node)
        {
            // Retained for the query (a sibling's chdir cannot release it).
            // Empty-path status requires no search or reconstructed pathname.
            auto queried = vfs_->query_metadata(*cwd);
            if (!queried)
            {
                return queried.status();
            }
            return file_status(queried.value(), held.value().start.mount_id);
        }
        // A process without an explicit cwd pin still uses the namespace root.
        path = "/";
    }
    auto context = path_context(dirfd, path);
    if (!context)
    {
        return context.status();
    }
    usize mount{};
    auto queried = vfs_->stat_at(
        context.value(),
        path,
        (flags & at_SYMLINK_NOFOLLOW) ? fs::FinalComponent::no_follow : fs::FinalComponent::follow,
        &mount
    );
    if (!queried)
    {
        return queried.status();
    }
    return file_status(queried.value(), mount);
}

void PosixService::directory_access(const FileDescriptor& entry)
{
    fs::notify::io(entry, fs::notify::access);
}

Result<usize> PosixService::getdents64(Fd fd, std::span<std::byte> out)
{
    usize written = 0;
    return enumerate_directory<DirectoryPolicy::native>(
        fd,
        [&](const fs::DirectoryEntry& source, u64 cookie) -> Result<usize>
        {
            const auto name = source.name.view();
            const usize reclen = align_up(19 + name.size() + 1, 8);
            if (reclen > out.size() - written)
            {
                return Status::overflow("getdents64 buffer too small");
            }
            write_native(out, written, cookie);
            write_native(out, written + 8, static_cast<i64>(cookie));
            write_native(out, written + 16, static_cast<u16>(reclen));
            out[written + 18] = static_cast<std::byte>(dirent_type(source.metadata.type));
            for (usize i = 0; i < name.size(); ++i)
            {
                out[written + 19 + i] = static_cast<std::byte>(name[i]);
            }
            for (usize i = 19 + name.size(); i < reclen; ++i)
            {
                out[written + i] = std::byte{0};
            }
            written += reclen;
            return reclen;
        }
    );
}

} // namespace ok::posix
