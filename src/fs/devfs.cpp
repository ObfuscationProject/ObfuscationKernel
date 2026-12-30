#include "ok/fs/devfs.hpp"

#include "ok/display/seat.hpp"
#include "ok/fs/mode_policy.hpp"

namespace ok::fs
{
namespace
{
using Kind = DeviceFileSystem::Kind;
constexpr std::array<std::string_view, DeviceFileSystem::device_count>
    device_names{"null", "zero", "full", "tty", "console", "ptmx", "random", "urandom"};
constexpr std::array<std::string_view, DeviceFileSystem::link_count> link_names{"fd", "stdin", "stdout", "stderr"};
constexpr std::array<std::string_view, DeviceFileSystem::link_count>
    link_targets{"/proc/self/fd", "/proc/self/fd/0", "/proc/self/fd/1", "/proc/self/fd/2"};

constexpr usize link_index(Kind kind)
{
    return static_cast<usize>(kind) - static_cast<usize>(Kind::fd);
}

constexpr std::string_view pts_digits{"0123456789"};
constexpr u64 directory_inode = 1, pts_directory_inode = 2, input_directory_inode = 3;
constexpr std::string_view display_names[]{"display0", "display1", "display2", "display3"};
constexpr std::string_view
    input_names[]{"event0", "event1", "event2", "event3", "event4", "event5", "event6", "event7"};
static_assert(std::size(display_names) == display_node_capacity && std::size(input_names) == input_node_capacity);
static_assert(display_major == OK_DISPLAY_NODE_MAJOR, "the display UAPI names the display node major");

constexpr TerminalNodeKind terminal_kind(Kind kind)
{
    switch (kind)
    {
        case Kind::controlling:
            return TerminalNodeKind::controlling;
        case Kind::console:
            return TerminalNodeKind::console;
        case Kind::multiplexer:
            return TerminalNodeKind::multiplexer;
        default:
            return TerminalNodeKind::none;
    }
}

// Linux device numbers; the memory devices keep their minor as the inode.
constexpr FilesystemDevice device_number(Kind kind)
{
    switch (kind)
    {
        case Kind::null:
            return {1, 3};
        case Kind::zero:
            return {1, 5};
        case Kind::random:
            return {1, 8};
        case Kind::urandom:
            return {1, 9};
        case Kind::full:
            return {1, 7};
        default:
            return terminal_device(terminal_kind(kind));
    }
}

constexpr u64 device_inode(Kind kind)
{
    return terminal_kind(kind) == TerminalNodeKind::none ? device_number(kind).minor
                                                         : terminal_inode(terminal_kind(kind));
}

// Linux devtmpfs modes: /dev/console is 0600, the others 0666.
constexpr u32 device_mode(Kind kind)
{
    return kind == Kind::console ? 0600u : 0666u;
}

// Fixed epoch timestamps with kernel provenance; the VFS supplies the device.
void kernel_attributes(FileAttributes& attributes, u64 inode)
{
    attributes.inode = inode;
    attributes.mark(Attribute::inode);
    attributes.mark(Attribute::blocks512);
    for (auto* time : {&attributes.access, &attributes.modification, &attributes.change})
    {
        *time = {.seconds = 0, .nanoseconds = 0, .source = TimestampSource::kernel_fixed};
    }
    attributes.mark(Attribute::access_time);
    attributes.mark(Attribute::modification_time);
    attributes.mark(Attribute::change_time);
}

Metadata device_metadata(u64 inode, FilesystemDevice number, u32 mode, u32 uid, u32 gid)
{
    Metadata result{
        .type = NodeType::device,
        .size = 0,
        .mode = mode_for(NodeType::device, mode),
        .uid = uid,
        .gid = gid,
        .link_count = 1,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    result.provider.type = ProviderType::devfs;
    kernel_attributes(result.attributes, inode);
    result.attributes.special = number;
    result.attributes.mark(Attribute::special_device);
    return result;
}

// Two links plus one for each subdirectory's "..", as on Linux.
Metadata directory_metadata(u64 inode, u32 subdirectories)
{
    Metadata result{
        .type = NodeType::directory,
        .size = 0,
        .mode = mode_for(NodeType::directory, 0755u),
        .uid = 0,
        .gid = 0,
        .link_count = 2 + subdirectories,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    result.provider.type = ProviderType::devfs;
    kernel_attributes(result.attributes, inode);
    return result;
}

// Owner and mode of seat0's nodes. The lease alone does not keep a program off
// the screen and the keyboard: whoever may open the nodes may take a free one.
struct SeatNodeAccess
{
    u32 uid{0}, gid{0}, mode{0600};
};

constexpr usize seat_node_count = display_node_capacity + input_node_capacity + 1;
constinit std::array<SeatNodeAccess, seat_node_count> seat_node_access{};
constinit smp::SpinLock seat_node_access_lock{};

SeatNodeAccess& access_of(DisplayNode node)
{
    switch (node.kind)
    {
        case DisplayNodeKind::display:
            return seat_node_access[node.index];
        case DisplayNodeKind::input:
            return seat_node_access[display_node_capacity + node.index];
        default:
            return seat_node_access[seat_node_count - 1];
    }
}

// Strict decimal: no sign, no leading zero, below the capacity.
bool pts_index(std::string_view name, u16& index)
{
    if (name.size() != 1 || name[0] < '0' || name[0] > '9')
    {
        return false;
    }
    const auto value = static_cast<usize>(name[0] - '0');
    if (value >= pts_capacity)
    {
        return false;
    }
    index = static_cast<u16>(value);
    return true;
}

static_assert(pts_capacity <= 10, "pts names are one decimal digit");
} // namespace

Status DeviceFileSystem::attach_terminals(VirtualFileSystem& vfs)
{
    auto* terminals = vfs.terminal_namespace();
    if (!terminals)
    {
        return Status::not_initialized("VFS has no terminal namespace");
    }
    return attach_terminals(*terminals);
}

Status DeviceFileSystem::attach_terminals(TerminalNamespace& terminals)
{
    if (terminals_ == &terminals)
    {
        return Status::success();
    }
    if (terminals_)
    {
        return Status::busy("device filesystem already has a terminal namespace");
    }
    if (auto status = terminals.bind_provider(this); !status)
    {
        return status;
    }
    terminals_ = &terminals;
    return Status::success();
}

std::string_view DeviceFileSystem::Device::name() const
{
    if (kind_ >= Kind::fd)
    {
        return link_names[link_index(kind_)];
    }
    return device_names[static_cast<usize>(kind_)];
}

Metadata DeviceFileSystem::Device::metadata() const
{
    if (kind_ >= Kind::fd)
    {
        Metadata result{
            .type = NodeType::symlink,
            .size = link_targets[link_index(kind_)].size(),
            .mode = mode_for(NodeType::symlink, 0777),
            .link_count = 1
        };
        kernel_attributes(result.attributes, kind_ == Kind::fd ? 10 : 32 + link_index(kind_));
        return result;
    }
    return device_metadata(device_inode(kind_), device_number(kind_), device_mode(kind_), 0, 0);
}

TerminalNode DeviceFileSystem::Device::terminal_node() const
{
    return {.kind = terminal_kind(kind_)};
}

Result<FileBuffer> DeviceFileSystem::Device::read(usize offset, usize count) const
{
    if (terminal_kind(kind_) != TerminalNodeKind::none)
    {
        return Status::unsupported("terminal nodes open through the terminal service");
    }
    FileBuffer bytes{};
    if (kind_ >= Kind::fd)
    {
        const auto target = link_targets[link_index(kind_)];
        while (offset < target.size() && bytes.size < count)
        {
            bytes.data[bytes.size++] = static_cast<std::byte>(target[offset++]);
        }
        return bytes;
    }
    if (kind_ != Kind::null)
    {
        bytes.size = count < bytes.data.size() ? count : bytes.data.size();
    }
    if (bytes.size && (kind_ == Kind::random || kind_ == Kind::urandom))
    {
        auto* source = owner_.terminals_ ? owner_.terminals_->entropy : nullptr;
        if (!source)
        {
            return Status::would_block("trusted entropy unavailable");
        }
        if (auto status = source->fill({bytes.data.data(), bytes.size}); !status)
        {
            return status;
        }
    }
    return bytes;
}

Status DeviceFileSystem::Device::write(usize, std::span<const std::byte>)
{
    if (terminal_kind(kind_) != TerminalNodeKind::none)
    {
        return Status::unsupported("terminal nodes open through the terminal service");
    }
    if (kind_ >= Kind::fd)
    {
        return Status::denied("fixed symlink");
    }
    return kind_ == Kind::full ? Status::no_space("device is full") : Status::success();
}

Metadata DeviceFileSystem::Directory::metadata() const
{
    u32 subdirectories = owner_.input_root_.present() ? 3 : 2; // pts, shm and optional input.
    for (const auto& directory : owner_.module_directories_)
    {
        subdirectories += !directory.name().empty();
    }
    return directory_metadata(directory_inode, subdirectories);
}

// Every /dev directory fits one listing page.
static_assert(
    DeviceFileSystem::max_root_entry_count <= directory_listing_capacity && pts_capacity <= directory_listing_capacity
    && input_node_capacity <= directory_listing_capacity
);

Result<DirectoryListing> DeviceFileSystem::Directory::list(DirectoryReadIntent) const
{
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    for (const auto& device : owner_.devices_)
    {
        auto& entry = listing.entries[listing.count++];
        if (auto status = entry.name.assign(device.name()); !status)
        {
            return status;
        }
        entry.metadata = device.metadata();
    }
    auto& entry = listing.entries[listing.count++];
    if (auto status = entry.name.assign(owner_.pts_root_.name()); !status)
    {
        return status;
    }
    entry.metadata = owner_.pts_root_.metadata();
    auto& shm = listing.entries[listing.count++];
    if (auto status = shm.name.assign(owner_.shm_root_.name()); !status)
    {
        return status;
    }
    shm.metadata = owner_.shm_root_.metadata();
    for (const auto& link : owner_.links_)
    {
        auto& entry = listing.entries[listing.count++];
        static_cast<void>(entry.name.assign(link.name()));
        entry.metadata = link.metadata();
    }
    const Node* seat_nodes[display_node_capacity + 2]{};
    usize seat_count = 0;
    for (const auto& display : owner_.displays_)
    {
        if (display.present())
        {
            seat_nodes[seat_count++] = &display;
        }
    }
    if (owner_.seat_.present())
    {
        seat_nodes[seat_count++] = &owner_.seat_;
    }
    if (owner_.input_root_.present())
    {
        seat_nodes[seat_count++] = &owner_.input_root_;
    }
    for (usize index = 0; index < seat_count; ++index)
    {
        auto& seat_entry = listing.entries[listing.count++];
        if (auto status = seat_entry.name.assign(seat_nodes[index]->name()); !status)
        {
            return status;
        }
        seat_entry.metadata = seat_nodes[index]->metadata();
    }
    // Module nodes without a directory, then module directories.
    auto add = [&](const Node& node) -> Status
    {
        if (listing.count == listing.entries.size())
        {
            return Status::success();
        }
        const auto name = node.name();
        if (name.empty())
        {
            return Status::success(); // Withdrawn meanwhile.
        }
        auto& module_entry = listing.entries[listing.count++];
        if (auto status = module_entry.name.assign(name); !status)
        {
            return status;
        }
        module_entry.metadata = node.metadata();
        return Status::success();
    };
    for (const auto& node : owner_.module_nodes_)
    {
        if (node.directory() == -1)
        {
            if (auto status = add(node); !status)
            {
                return status;
            }
        }
    }
    for (const auto& directory : owner_.module_directories_)
    {
        if (!directory.name().empty())
        {
            if (auto status = add(directory); !status)
            {
                return status;
            }
        }
    }
    return result;
}

Result<PathString> DeviceFileSystem::Directory::directory_path(const Node& root) const
{
    if (&root != this)
    {
        return Status::not_found("directory is outside this root");
    }
    return PathString{};
}

Node* DeviceFileSystem::Directory::lookup(std::string_view child)
{
    for (auto& link : owner_.links_)
    {
        if (child == link.name())
        {
            return &link;
        }
    }
    for (auto& device : owner_.devices_)
    {
        if (device.name() == child)
        {
            return &device;
        }
    }
    if (child == owner_.shm_root_.name())
    {
        return &owner_.shm_root_;
    }
    if (child == owner_.pts_root_.name())
    {
        return &owner_.pts_root_;
    }
    for (auto& display : owner_.displays_)
    {
        if (display.name() == child)
        {
            return display.present() ? &display : nullptr;
        }
    }
    if (child == owner_.seat_.name())
    {
        return owner_.seat_.present() ? &owner_.seat_ : nullptr;
    }
    if (child == owner_.input_root_.name())
    {
        return owner_.input_root_.present() ? &owner_.input_root_ : nullptr;
    }
    if (const auto node = owner_.modules_->find_node(-1, child))
    {
        return &owner_.module_nodes_[*node];
    }
    if (const auto directory = owner_.modules_->find_directory(child))
    {
        return &owner_.module_directories_[*directory];
    }
    return nullptr;
}

Metadata DeviceFileSystem::Subdirectory::metadata() const
{
    return directory_metadata(shm_ ? 4 : pts_directory_inode, 0);
}

Result<DirectoryListing> DeviceFileSystem::Subdirectory::list(DirectoryReadIntent) const
{
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    if (shm_)
    {
        return result;
    }
    for (const auto& device : owner_.pts_)
    {
        if (!device.view().present)
        {
            continue;
        }
        auto& entry = listing.entries[listing.count++];
        if (auto status = entry.name.assign(device.name()); !status)
        {
            return status;
        }
        entry.metadata = device.metadata();
    }
    return result;
}

Result<PathString> DeviceFileSystem::Subdirectory::directory_path(const Node& root) const
{
    PathString path;
    if (&root == this)
    {
        return path;
    }
    if (&root != &owner_.root_)
    {
        return Status::not_found("directory is outside this root");
    }
    if (auto status = path.assign(shm_ ? "/shm" : "/pts"); !status)
    {
        return status;
    }
    return path;
}

Node* DeviceFileSystem::Subdirectory::lookup(std::string_view child)
{
    if (child == "..")
    {
        return &owner_.root_;
    }
    u16 index{};
    if (shm_ || !pts_index(child, index) || !owner_.pts_[index].view().present)
    {
        return nullptr;
    }
    return &owner_.pts_[index];
}

std::string_view DeviceFileSystem::PtsDevice::name() const
{
    return pts_digits.substr(index_, 1);
}

PtsEntryView DeviceFileSystem::PtsDevice::view() const
{
    return owner_.terminals_ ? owner_.terminals_->entry(index_) : PtsEntryView{};
}

Metadata DeviceFileSystem::PtsDevice::metadata() const
{
    const auto entry = view();
    return device_metadata(
        terminal_inode(TerminalNodeKind::pts_slave, index_),
        terminal_device(TerminalNodeKind::pts_slave, index_),
        entry.mode,
        entry.uid,
        entry.gid
    );
}

// A reference kept across the master's last close is stale: ENOENT.
Result<Metadata> DeviceFileSystem::PtsDevice::query_metadata() const
{
    if (!view().present)
    {
        return Status::not_found("pts entry was removed");
    }
    return metadata();
}

TerminalNode DeviceFileSystem::PtsDevice::terminal_node() const
{
    return {.kind = TerminalNodeKind::pts_slave, .index = index_, .generation = view().generation};
}

Result<FileBuffer> DeviceFileSystem::PtsDevice::read(usize, usize) const
{
    return Status::unsupported("terminal nodes open through the terminal service");
}

Status DeviceFileSystem::PtsDevice::write(usize, std::span<const std::byte>)
{
    return Status::unsupported("terminal nodes open through the terminal service");
}

std::string_view DeviceFileSystem::SeatDevice::name() const
{
    switch (node_.kind)
    {
        case DisplayNodeKind::display:
            return display_names[node_.index];
        case DisplayNodeKind::input:
            return input_names[node_.index];
        case DisplayNodeKind::seat:
            return "seat0";
        case DisplayNodeKind::none:
            break;
    }
    return {};
}

Metadata DeviceFileSystem::SeatDevice::metadata() const
{
    const auto number = display_device_number(node_);
    smp::ScopedSpinLock guard(seat_node_access_lock);
    const auto& access = access_of(node_);
    return device_metadata(u64{number.major} * 256 + number.minor, number, access.mode, access.uid, access.gid);
}

// Root only, for chmod as well: the owner the policy names holds the seat for
// its user, it does not decide who else may.
ModeChangeResult DeviceFileSystem::SeatDevice::change_mode(u32 mode, user::Credentials caller)
{
    if (!present())
    {
        return ModeChangeResult::failure(Status::not_found("seat device is not attached"));
    }
    if (caller.euid != user::root_uid)
    {
        return ModeChangeResult::failure(Status::permission("only root changes a seat node"));
    }
    smp::ScopedSpinLock guard(seat_node_access_lock);
    access_of(node_).mode = mode & 0777u;
    return ModeChangeResult::applied();
}

ModeChangeResult DeviceFileSystem::SeatDevice::change_owner(u32 uid, u32 gid, user::Credentials caller)
{
    if (!present())
    {
        return ModeChangeResult::failure(Status::not_found("seat device is not attached"));
    }
    smp::ScopedSpinLock guard(seat_node_access_lock);
    auto& access = access_of(node_);
    const auto decision = owner_change_policy(access.uid, access.gid, access.mode, uid, gid, caller);
    if (!decision.authorized)
    {
        return ModeChangeResult::failure(Status::permission("only root changes a seat node"));
    }
    access = {decision.uid, decision.gid, decision.permissions};
    return ModeChangeResult::applied();
}

bool DeviceFileSystem::SeatDevice::present() const
{
    auto& seat = display::seat();
    switch (node_.kind)
    {
        case DisplayNodeKind::display:
            return seat.has_scanout(node_.index);
        case DisplayNodeKind::input:
            return seat.has_input(node_.index);
        case DisplayNodeKind::seat:
            return seat.scanout_count() || seat.input_count();
        case DisplayNodeKind::none:
            break;
    }
    return false;
}

Metadata DeviceFileSystem::InputDirectory::metadata() const
{
    return directory_metadata(input_directory_inode, 0);
}

bool DeviceFileSystem::InputDirectory::present() const
{
    return display::seat().input_count() != 0;
}

Result<DirectoryListing> DeviceFileSystem::InputDirectory::list(DirectoryReadIntent) const
{
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    for (const auto& device : owner_.inputs_)
    {
        if (!device.present())
        {
            continue;
        }
        auto& entry = listing.entries[listing.count++];
        if (auto status = entry.name.assign(device.name()); !status)
        {
            return status;
        }
        entry.metadata = device.metadata();
    }
    return result;
}

Result<PathString> DeviceFileSystem::InputDirectory::directory_path(const Node& root) const
{
    PathString path;
    if (&root == this)
    {
        return path;
    }
    if (&root != &owner_.root_)
    {
        return Status::not_found("directory is outside this root");
    }
    if (auto status = path.assign("/input"); !status)
    {
        return status;
    }
    return path;
}

Node* DeviceFileSystem::InputDirectory::lookup(std::string_view child)
{
    if (child == "..")
    {
        return &owner_.root_;
    }
    for (auto& device : owner_.inputs_)
    {
        if (device.name() == child)
        {
            return device.present() ? &device : nullptr;
        }
    }
    return nullptr;
}

// Module nodes (docs/modules/module-files.md): inodes above the kernel's own
// (major * 256 + minor), so a module major never aliases a kernel node.
namespace
{
constexpr u64 module_node_inode_base = 0x10000, module_directory_inode_base = 0x8;
} // namespace

std::string_view DeviceFileSystem::ModuleNode::name() const
{
    return owner_.modules_->node_name(index_);
}

i32 DeviceFileSystem::ModuleNode::directory() const
{
    const auto view = owner_.modules_->node(index_);
    return view.used ? view.directory : -2;
}

Metadata DeviceFileSystem::ModuleNode::metadata() const
{
    const auto view = owner_.modules_->node(index_);
    const FilesystemDevice number{view.major, view.minor};
    return device_metadata(
        module_node_inode_base + u64{view.major} * 256 + view.minor,
        number,
        view.mode,
        view.uid,
        view.gid
    );
}

ModeChangeResult DeviceFileSystem::ModuleNode::change_mode(u32 mode, user::Credentials caller)
{
    return owner_.modules_->change_audio_access(index_, caller, mode, 0, 0);
}

ModeChangeResult DeviceFileSystem::ModuleNode::change_owner(u32 uid, u32 gid, user::Credentials caller)
{
    return owner_.modules_->change_audio_access(index_, caller, {}, uid, gid);
}

// A reference kept across the node's withdrawal is stale: ENOENT.
Result<Metadata> DeviceFileSystem::ModuleNode::query_metadata() const
{
    if (!owner_.modules_->node(index_).used)
    {
        return Status::not_found("module node was withdrawn");
    }
    return metadata();
}

ModuleDevice DeviceFileSystem::ModuleNode::module_device() const
{
    const auto view = owner_.modules_->node(index_);
    // Even a withdrawn slot is a module node. Its generation is then zero.
    return {view.major, view.minor, index_, view.generation};
}

std::string_view DeviceFileSystem::ModuleDirectory::name() const
{
    return owner_.modules_->directory_name(index_);
}

Metadata DeviceFileSystem::ModuleDirectory::metadata() const
{
    return directory_metadata(module_directory_inode_base + index_, 0);
}

Result<DirectoryListing> DeviceFileSystem::ModuleDirectory::list(DirectoryReadIntent) const
{
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    for (const auto& node : owner_.module_nodes_)
    {
        if (node.directory() != static_cast<i32>(index_))
        {
            continue;
        }
        const auto name = node.name();
        if (name.empty())
        {
            continue;
        }
        auto& entry = listing.entries[listing.count++];
        if (auto status = entry.name.assign(name); !status)
        {
            return status;
        }
        entry.metadata = node.metadata();
    }
    return result;
}

Result<PathString> DeviceFileSystem::ModuleDirectory::directory_path(const Node& root) const
{
    PathString path;
    if (&root == this)
    {
        return path;
    }
    if (&root != &owner_.root_)
    {
        return Status::not_found("directory is outside this root");
    }
    if (auto status = path.append('/'); !status)
    {
        return status;
    }
    if (auto status = path.append(name()); !status)
    {
        return status;
    }
    return path;
}

Node* DeviceFileSystem::ModuleDirectory::lookup(std::string_view child)
{
    if (child == "..")
    {
        return &owner_.root_;
    }
    if (const auto node = owner_.modules_->find_node(static_cast<i32>(index_), child))
    {
        return &owner_.module_nodes_[*node];
    }
    return nullptr;
}
} // namespace ok::fs
