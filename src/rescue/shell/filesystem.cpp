#include "ok/apps/shell.hpp"
#include "ok/core/kernel.hpp"
#include "shell_private.hpp"

namespace ok
{

using shell_detail::after_first_word;
using shell_detail::as_bytes;
using shell_detail::first_word;
using shell_detail::trim;

namespace
{

Result<u32> parse_mode(std::string_view text)
{
    text = trim(text);
    if (text.empty())
    {
        return Status::invalid_argument("mode is required");
    }
    u32 value = 0;
    for (const auto ch : text)
    {
        if (ch < '0' || ch > '7')
        {
            return Status::invalid_argument("mode must be octal");
        }
        value = (value << 3) | static_cast<u32>(ch - '0');
        if (value > 07777u)
        {
            return Status::invalid_argument("mode is out of range");
        }
    }
    return value;
}

} // namespace

Status KernelDebugShell::command_echo(std::string_view text)
{
    bool newline = true;
    text = trim(text);
    if (first_word(text) == "-n")
    {
        newline = false;
        text = after_first_word(text);
    }
    if (auto status = append(text); !status.ok())
    {
        return status;
    }
    return newline ? append("\n") : Status::success();
}

Status KernelDebugShell::command_pwd()
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (auto status = append(kernel_->posix().getcwd()); !status.ok())
    {
        return status;
    }
    return append("\n");
}

Status KernelDebugShell::command_cd(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    return kernel_->posix().chdir(resolved.value());
}

Status KernelDebugShell::command_ls(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }

    struct LsOptions
    {
        bool all{false};
        bool human{false};
        bool long_format{false};
        std::string_view path{};
    };

    LsOptions options{};
    auto remaining = trim(path);
    while (!remaining.empty())
    {
        const auto word = first_word(remaining);
        remaining = after_first_word(remaining);
        if (word.size() > 1 && word.front() == '-')
        {
            for (usize i = 1; i < word.size(); ++i)
            {
                switch (word[i])
                {
                    case 'a':
                        options.all = true;
                        break;
                    case 'h':
                        options.human = true;
                        break;
                    case 'l':
                        options.long_format = true;
                        break;
                    default:
                        return Status::unsupported("unsupported ls option");
                }
            }
            continue;
        }
        if (!options.path.empty())
        {
            return Status::unsupported("ls supports one path");
        }
        options.path = word;
    }

    auto resolved = resolve_path(options.path);
    if (!resolved)
    {
        return resolved.status();
    }
    auto root_stat = kernel_->posix().stat(resolved.value());
    if (!root_stat)
    {
        return root_stat.status();
    }
    if (root_stat.value().type != fs::NodeType::directory)
    {
        return Status::invalid_argument("path is not a directory");
    }
    if (auto status = kernel_->posix().access(resolved.value(), posix::r_OK | posix::x_OK); !status.ok())
    {
        return status;
    }
    auto listing = kernel_->vfs().list(resolved.value());
    if (!listing)
    {
        return listing.status();
    }

    auto append_char = [this](char value) { return output_.append(value); };
    auto append_mode = [&](fs::Metadata metadata) -> Status
    {
        char type = '-';
        switch (metadata.type)
        {
            case fs::NodeType::directory:
                type = 'd';
                break;
            case fs::NodeType::regular:
                type = '-';
                break;
            case fs::NodeType::device:
                type = 'c';
                break;
            case fs::NodeType::symlink:
                type = 'l';
                break;
            case fs::NodeType::fifo:
                type = 'p';
                break;
            case fs::NodeType::socket:
                type = 's';
                break;
        }
        if (auto status = append_char(type); !status.ok())
        {
            return status;
        }
        constexpr u32 bits[] = {0400u, 0200u, 0100u, 0040u, 0020u, 0010u, 0004u, 0002u, 0001u};
        constexpr char chars[] = {'r', 'w', 'x', 'r', 'w', 'x', 'r', 'w', 'x'};
        for (usize i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i)
        {
            if (auto status = append_char((metadata.mode & bits[i]) != 0 ? chars[i] : '-'); !status.ok())
            {
                return status;
            }
        }
        return Status::success();
    };
    auto append_size = [&](usize size) -> Status
    {
        if (!options.human)
        {
            return append_unsigned(size);
        }
        if (size >= 1024 * 1024)
        {
            if (auto status = append_unsigned((size + 1024 * 1024 - 1) / (1024 * 1024)); !status.ok())
            {
                return status;
            }
            return append("M");
        }
        if (size >= 1024)
        {
            if (auto status = append_unsigned((size + 1023) / 1024); !status.ok())
            {
                return status;
            }
            return append("K");
        }
        if (auto status = append_unsigned(size); !status.ok())
        {
            return status;
        }
        return append("B");
    };
    auto append_user_name = [&](u32 uid) -> Status
    {
        if (const auto* account = kernel_->user_space().users().find_by_uid(uid); account != nullptr)
        {
            return append(account->name.view());
        }
        return append_unsigned(uid);
    };
    auto append_group_name = [&](u32 gid) -> Status
    {
        if (const auto* account = kernel_->user_space().users().find_by_gid(gid); account != nullptr)
        {
            return append(account->name.view());
        }
        return append_unsigned(gid);
    };
    auto append_name = [&](std::string_view name, fs::Metadata metadata) -> Status
    {
        if (auto status = append(name); !status.ok())
        {
            return status;
        }
        if (metadata.type == fs::NodeType::directory)
        {
            return append("/");
        }
        return Status::success();
    };
    auto append_entry = [&](std::string_view name, fs::Metadata metadata) -> Status
    {
        if (options.long_format)
        {
            if (auto status = append_mode(metadata); !status.ok())
            {
                return status;
            }
            if (auto status = append(" "); !status.ok())
            {
                return status;
            }
            if (auto status = append_unsigned(metadata.link_count); !status.ok())
            {
                return status;
            }
            if (auto status = append(" "); !status.ok())
            {
                return status;
            }
            if (auto status = append_user_name(metadata.uid); !status.ok())
            {
                return status;
            }
            if (auto status = append(" "); !status.ok())
            {
                return status;
            }
            if (auto status = append_group_name(metadata.gid); !status.ok())
            {
                return status;
            }
            if (auto status = append(" "); !status.ok())
            {
                return status;
            }
            if (auto status = append_size(metadata.size); !status.ok())
            {
                return status;
            }
            if (auto status = append(" "); !status.ok())
            {
                return status;
            }
        }
        if (auto status = append_name(name, metadata); !status.ok())
        {
            return status;
        }
        return append("\n");
    };

    if (options.all)
    {
        const auto metadata = fs::Metadata{
            .type = root_stat.value().type,
            .size = root_stat.value().size,
            .mode = root_stat.value().mode,
            .uid = root_stat.value().uid,
            .gid = root_stat.value().gid,
            .link_count = root_stat.value().link_count,
            .block_size = root_stat.value().block_size,
            .blocks = root_stat.value().blocks
        };
        if (auto status = append_entry(".", metadata); !status.ok())
        {
            return status;
        }
        if (auto status = append_entry("..", metadata); !status.ok())
        {
            return status;
        }
    }
    for (usize i = 0; i < listing.value().count; ++i)
    {
        const auto& entry = listing.value().entries[i];
        const auto name = entry.name.view();
        if (!options.all && !name.empty() && name.front() == '.')
        {
            continue;
        }
        if (auto status = append_entry(name, entry.metadata); !status.ok())
        {
            return status;
        }
    }
    return Status::success();
}

Status KernelDebugShell::command_cat(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("cat requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    auto fd = kernel_->posix().open(resolved.value(), posix::o_RDONLY);
    if (!fd)
    {
        return fd.status();
    }
    std::array<std::byte, fs::max_file_data> buffer{};
    auto read = kernel_->posix().read(fd.value(), buffer);
    static_cast<void>(kernel_->posix().close(fd.value()));
    if (!read)
    {
        return read.status();
    }
    for (usize i = 0; i < read.value(); ++i)
    {
        if (auto status = output_.append(static_cast<char>(buffer[i])); !status.ok())
        {
            return status;
        }
    }
    if (read.value() == 0 || output_.view().back() != '\n')
    {
        return append("\n");
    }
    return Status::success();
}

Status KernelDebugShell::command_cp(std::string_view args)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    const auto source_path = first_word(args);
    const auto target_path = trim(after_first_word(args));
    if (source_path.empty() || target_path.empty())
    {
        return Status::invalid_argument("cp requires a source and destination");
    }
    auto source = resolve_path(source_path);
    if (!source)
    {
        return source.status();
    }
    FixedString<96> resolved_source;
    if (auto status = resolved_source.assign(source.value()); !status.ok())
    {
        return status;
    }
    auto target = resolve_path(target_path);
    if (!target)
    {
        return target.status();
    }
    FixedString<96> resolved_target;
    if (auto status = resolved_target.assign(target.value()); !status.ok())
    {
        return status;
    }
    auto in = kernel_->posix().open(resolved_source.view(), posix::o_RDONLY);
    if (!in)
    {
        return in.status();
    }
    auto& posix = kernel_->posix();
    const auto copy = [&]() -> Status
    {
        const auto from = posix.fstat(in.value());
        if (!from)
        {
            return from.status();
        }
        // Opening the target for writing empties it.
        if (const auto to = posix.stat(resolved_target.view());
            to && to.value().attributes.has(fs::Attribute::inode) && from.value().attributes.has(fs::Attribute::inode)
            && to.value().attributes.inode == from.value().attributes.inode
            && to.value().attributes.device == from.value().attributes.device)
        {
            return Status::invalid_argument("source and destination are the same file");
        }
        auto out = posix.open(resolved_target.view(), posix::o_CREAT | posix::o_WRONLY | posix::o_TRUNC);
        if (!out)
        {
            return out.status();
        }
        std::array<std::byte, fs::max_file_data> buffer{};
        Status status{};
        while (status)
        {
            const auto read = posix.read(in.value(), buffer);
            if (!read || !read.value())
            {
                status = read.status();
                break;
            }
            for (usize done = 0; status && done < read.value();)
            {
                const auto written =
                    posix.write(out.value(), std::span<const std::byte>{buffer}.subspan(done, read.value() - done));
                status = written && !written.value() ? Status::no_space("nothing written") : written.status();
                done += written ? written.value() : 0;
            }
        }
        const auto closed = posix.close(out.value());
        return status ? closed : status;
    };
    const auto status = copy();
    static_cast<void>(posix.close(in.value()));
    return status;
}

Status KernelDebugShell::command_mv(std::string_view args)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    const auto source_path = first_word(args);
    const auto target_path = trim(after_first_word(args));
    if (source_path.empty() || target_path.empty())
    {
        return Status::invalid_argument("mv requires a source and destination");
    }
    FixedString<96> source;
    if (auto resolved = resolve_path(source_path); !resolved)
    {
        return resolved.status();
    }
    else if (auto status = source.assign(resolved.value()); !status)
    {
        return status;
    }
    const auto target = resolve_path(target_path);
    if (!target)
    {
        return target.status();
    }
    const auto renamed = kernel_->posix().rename(source.view(), target.value());
    if (renamed || (renamed.code() != StatusCode::cross_device && renamed.code() != StatusCode::unsupported))
    {
        return renamed;
    }
    if (auto status = command_cp(args); !status)
    {
        return status;
    }
    return command_rm(source_path);
}

Status KernelDebugShell::command_touch(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("touch requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    auto fd = kernel_->posix().open(resolved.value(), posix::o_CREAT | posix::o_RDWR);
    if (!fd)
    {
        return fd.status();
    }
    return kernel_->posix().close(fd.value());
}

Status KernelDebugShell::command_mkdir(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("mkdir requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    return kernel_->posix().mkdir(resolved.value());
}

Status KernelDebugShell::command_rm(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("rm requires a path");
    }
    path = trim(path);
    bool remove_directory = false;
    if (first_word(path) == "-r" || first_word(path) == "-d")
    {
        remove_directory = true;
        path = after_first_word(path);
    }
    if (path.empty())
    {
        return Status::invalid_argument("rm requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    if (remove_directory)
    {
        return kernel_->posix().rmdir(resolved.value());
    }
    return kernel_->posix().unlink(resolved.value());
}

Status KernelDebugShell::command_rmdir(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("rmdir requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    return kernel_->posix().rmdir(resolved.value());
}

Status KernelDebugShell::command_stat(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (trim(path).empty())
    {
        return Status::invalid_argument("stat requires a path");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    auto stat = kernel_->posix().stat(resolved.value());
    if (!stat)
    {
        return stat.status();
    }
    if (auto status = append_node_type(stat.value().type); !status.ok())
    {
        return status;
    }
    if (auto status = append(" size="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().size); !status.ok())
    {
        return status;
    }
    if (auto status = append(" mode="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().mode); !status.ok())
    {
        return status;
    }
    if (auto status = append(" uid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().uid); !status.ok())
    {
        return status;
    }
    if (auto status = append(" gid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().gid); !status.ok())
    {
        return status;
    }
    if (auto status = append(" links="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().link_count); !status.ok())
    {
        return status;
    }
    if (auto status = append(" blocks="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().blocks); !status.ok())
    {
        return status;
    }
    if (auto status = append(" blksize="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(stat.value().block_size); !status.ok())
    {
        return status;
    }
    return append("\n");
}

Status KernelDebugShell::command_chmod(std::string_view args)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    const auto mode_text = first_word(args);
    const auto path = trim(after_first_word(args));
    if (mode_text.empty() || path.empty())
    {
        return Status::invalid_argument("chmod requires a mode and path");
    }
    auto mode = parse_mode(mode_text);
    if (!mode)
    {
        return mode.status();
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    return kernel_->posix().chmod(resolved.value(), mode.value());
}

Status KernelDebugShell::command_chown(std::string_view args)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    const auto user_name = first_word(args);
    const auto path = trim(after_first_word(args));
    if (user_name.empty() || path.empty())
    {
        return Status::invalid_argument("chown requires a user and path");
    }
    const auto* account = kernel_->user_space().users().find_by_name(user_name);
    if (account == nullptr || account->kernel_space)
    {
        return Status::not_found("filesystem owner user not found");
    }
    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    return kernel_->posix().chown(resolved.value(), account->uid, account->gid);
}

Status KernelDebugShell::command_users()
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    for (const auto* name : {"kernel", "root", "user"})
    {
        const auto* account = kernel_->user_space().users().find_by_name(name);
        if (account == nullptr)
        {
            continue;
        }
        if (account->kernel_space && session_user_name_.view() != "kernel")
        {
            continue;
        }
        if (auto status = append(account->name.view()); !status.ok())
        {
            return status;
        }
        if (auto status = append(" uid="); !status.ok())
        {
            return status;
        }
        if (auto status = append_unsigned(account->uid); !status.ok())
        {
            return status;
        }
        if (auto status = append(" gid="); !status.ok())
        {
            return status;
        }
        if (auto status = append_unsigned(account->gid); !status.ok())
        {
            return status;
        }
        if (account->kernel_space)
        {
            if (auto status = append(" scope=debug-shell"); !status.ok())
            {
                return status;
            }
        }
        if (auto status = append("\n"); !status.ok())
        {
            return status;
        }
    }
    return Status::success();
}

Status KernelDebugShell::command_file_manager(std::string_view path)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }

    const auto mode = first_word(path);
    if (mode == "close")
    {
        return kernel_->close_file_manager();
    }
    if (mode == "tui" || mode == "ls" || mode == "status")
    {
        auto target = after_first_word(path);
        auto resolved = resolve_path(target);
        if (!resolved)
        {
            return resolved.status();
        }
        FixedString<4096> snapshot;
        if (auto status =
                kernel_->file_manager()
                    .render_tui(kernel_->vfs(), resolved.value(), kernel_->posix().user_credentials(), snapshot);
            !status.ok())
        {
            return status;
        }
        return append(snapshot.view());
    }
    if (mode == "gui")
    {
        path = after_first_word(path);
    }
    else if (!mode.empty() && mode.front() == '-')
    {
        return Status::unsupported("fm supports: fm [gui|tui|close] [path]");
    }

    auto resolved = resolve_path(path);
    if (!resolved)
    {
        return resolved.status();
    }
    if (auto status = kernel_->open_file_manager(resolved.value(), true); !status.ok())
    {
        return status;
    }
    if (auto status = append("file manager: "); !status.ok())
    {
        return status;
    }
    if (auto status = append(resolved.value()); !status.ok())
    {
        return status;
    }
    return append("\n");
}

Status KernelDebugShell::command_whoami()
{
    if (auto status = append_session_user(); !status.ok())
    {
        return status;
    }
    return append("\n");
}

Status KernelDebugShell::command_id()
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    const auto credentials = kernel_->posix().user_credentials();
    if (auto status = append("uid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(credentials.uid); !status.ok())
    {
        return status;
    }
    if (auto status = append("("); !status.ok())
    {
        return status;
    }
    if (auto status = append_session_user(); !status.ok())
    {
        return status;
    }
    if (auto status = append(") gid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(credentials.gid); !status.ok())
    {
        return status;
    }
    if (auto status = append(" euid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(credentials.euid); !status.ok())
    {
        return status;
    }
    if (auto status = append(" egid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(credentials.egid); !status.ok())
    {
        return status;
    }
    if (auto status = append(" kernel_space="); !status.ok())
    {
        return status;
    }
    if (auto status = append(credentials.kernel_space ? "1" : "0"); !status.ok())
    {
        return status;
    }
    return append("\n");
}

Status KernelDebugShell::command_su(std::string_view user)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    user = trim(user);
    if (user.empty())
    {
        user = "root";
    }
    auto active = kernel_->posix().user_credentials();
    if (auto status = kernel_->user_space().switch_credentials(active, user); !status.ok())
    {
        return status;
    }
    previous_credentials_ = kernel_->posix().user_credentials();
    if (auto status = previous_session_user_name_.assign(session_user_name_.view()); !status.ok())
    {
        return status;
    }
    has_previous_session_ = true;
    if (auto status = kernel_->posix().set_credentials(active); !status.ok())
    {
        return status;
    }
    if (auto status = session_user_name_.assign(user); !status.ok())
    {
        return status;
    }
    if (auto status = refresh_process_credentials(); !status.ok())
    {
        return status;
    }
    return command_whoami();
}

Status KernelDebugShell::command_exit(std::string_view args)
{
    if (kernel_ == nullptr)
    {
        return Status::not_initialized("shell has no kernel");
    }
    if (!trim(args).empty())
    {
        return Status::unsupported("exit does not accept arguments");
    }

    if (has_previous_session_)
    {
        if (auto status = kernel_->posix().set_credentials(previous_credentials_); !status.ok())
        {
            return status;
        }
        if (auto status = session_user_name_.assign(previous_session_user_name_.view()); !status.ok())
        {
            return status;
        }
        previous_session_user_name_.clear();
        has_previous_session_ = false;
        if (auto status = refresh_process_credentials(); !status.ok())
        {
            return status;
        }
        return command_whoami();
    }

    auto active = kernel_->posix().user_credentials();
    if (active.kernel_space || session_user_name_.view() == "kernel")
    {
        return close_gui();
    }

    if (auto status = kernel_->posix().set_credentials(user::root_credentials()); !status.ok())
    {
        return status;
    }
    if (auto status = session_user_name_.assign("root"); !status.ok())
    {
        return status;
    }
    return close_gui();
}

} // namespace ok
