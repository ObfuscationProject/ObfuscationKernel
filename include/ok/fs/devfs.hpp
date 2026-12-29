#pragma once

#include "ok/fs/display_node.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/fs/terminal_node.hpp"
#include "ok/fs/vfs.hpp"

#include <utility>

namespace ok::fs
{
// Character devices whose behavior is a kernel mechanism. The directory has a
// fixed set of nodes that live as long as the object; where it is mounted
// (normally /dev) is distribution policy.
//
//   fd       link to /proc/self/fd, with stdin, stdout and stderr linking to its entries
//   null     reads end of file, writes are discarded
//   zero     reads zero bytes, writes are discarded
//   full     reads zero bytes, writes fail with ENOSPC
//   tty      the caller's controlling terminal
//   console  the serial console terminal
//   ptmx     allocates a PTY pair and opens its master
//   pts/N    the slave of PTY pair N, listed while its master is open
//   displayN the display seat0 attached as N (docs/modules/display-input.md)
//   seat0    the seat lease, listed once seat0 has any device
//   input/eventN the input device seat0 attached as N
//   NAME, DIR/NAME  a native module's character device node (dri/card0,
//            dri/renderD128), listed while the module publishes it
//            (docs/modules/module-files.md)
//
// The display, input and seat nodes are listed and looked up only while seat0
// has the device; their descriptors are served by the native runtime.
// The terminal nodes and pts entries are names only: open() converts them
// through the scheduler (docs/modules/tty.md sections 2 and 3). /dev/pts lists
// nothing until attach_terminals links the scheduler's terminal namespace.
class DeviceFileSystem final
{
public:
    enum class Kind : u8
    {
        null,
        zero,
        full,
        controlling,
        console,
        multiplexer,
        random,
        urandom,
        fd,
        standard_input,
        standard_output,
        standard_error
    };
    static constexpr usize device_count = 8;
    static constexpr usize link_count = 4;
    static constexpr usize root_entry_count = device_count + 2 + link_count; // Devices, pts, shm and links.
    // With every seat0 device attached: displays, seat0 and the input directory.
    // Module nodes and directories add up to ModuleFileTable::root_entry_capacity.
    static constexpr usize max_root_entry_count =
        root_entry_count + display_node_capacity + 2 + ModuleFileTable::root_entry_capacity;

    // Constant-initialized: kernel images run no dynamic initializers, so a
    // global instance must not need one. Module nodes come from the kernel's
    // module file table unless attach_module_files names another (models).
    constexpr DeviceFileSystem()
        : DeviceFileSystem(
              std::make_index_sequence<pts_capacity>{},
              std::make_index_sequence<ModuleFileTable::node_capacity>{},
              std::make_index_sequence<ModuleFileTable::directory_capacity>{}
          )
    {
    }

    DeviceFileSystem(const DeviceFileSystem&) = delete;
    DeviceFileSystem& operator=(const DeviceFileSystem&) = delete;
    DeviceFileSystem(DeviceFileSystem&&) = delete;
    DeviceFileSystem& operator=(DeviceFileSystem&&) = delete;

    [[nodiscard]] Node& root()
    {
        return root_;
    }

    // Links the terminal namespace the VFS carries (PosixService attaches the
    // scheduler's). Call it before mounting; the same namespace again succeeds,
    // another one is busy, and a VFS without one is not_initialized.
    Status attach_terminals(VirtualFileSystem& vfs);
    Status attach_terminals(TerminalNamespace& terminals);

    [[nodiscard]] const TerminalNamespace* terminals() const
    {
        return terminals_;
    }

    void attach_module_files(ModuleFileTable& table)
    {
        modules_ = &table;
    }

    [[nodiscard]] ModuleFileTable& module_files() const
    {
        return *modules_;
    }

private:
    template <usize... Index, usize... NodeIndex, usize... DirectoryIndex>
    constexpr explicit DeviceFileSystem(
        std::index_sequence<Index...>,
        std::index_sequence<NodeIndex...>,
        std::index_sequence<DirectoryIndex...>
    )
        : root_(*this)
        , pts_root_(*this)
        , shm_root_(*this, true)
        , input_root_(*this)
        , devices_{Device{*this, Kind::null}, Device{*this, Kind::zero}, Device{*this, Kind::full}, Device{*this, Kind::controlling}, Device{*this, Kind::console}, Device{*this, Kind::multiplexer}, Device{*this, Kind::random}, Device{*this, Kind::urandom}}
        , pts_{PtsDevice{*this, static_cast<u16>(Index)}...}
        , displays_{SeatDevice{*this, {DisplayNodeKind::display, 0}}, SeatDevice{*this, {DisplayNodeKind::display, 1}}, SeatDevice{*this, {DisplayNodeKind::display, 2}}, SeatDevice{*this, {DisplayNodeKind::display, 3}}}
        , inputs_{SeatDevice{*this, {DisplayNodeKind::input, 0}}, SeatDevice{*this, {DisplayNodeKind::input, 1}}, SeatDevice{*this, {DisplayNodeKind::input, 2}}, SeatDevice{*this, {DisplayNodeKind::input, 3}}, SeatDevice{*this, {DisplayNodeKind::input, 4}}, SeatDevice{*this, {DisplayNodeKind::input, 5}}, SeatDevice{*this, {DisplayNodeKind::input, 6}}, SeatDevice{*this, {DisplayNodeKind::input, 7}}}
        , seat_{*this, {DisplayNodeKind::seat, 0}}
        , module_nodes_{ModuleNode{*this, static_cast<u16>(NodeIndex)}...}
        , module_directories_{ModuleDirectory{*this, static_cast<u16>(DirectoryIndex)}...}
    {
    }

    static_assert(
        display_node_capacity == 4 && input_node_capacity == 8,
        "the constructor names four displays and eight inputs"
    );

    class Device final : public Node
    {
    public:
        constexpr Device(const DeviceFileSystem& owner, Kind kind)
            : owner_(owner)
            , kind_(kind)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;
        Result<FileBuffer> read(usize offset, usize count) const override;
        Status write(usize offset, std::span<const std::byte> data) override;

        Status truncate(usize) override
        {
            return Status::success();
        }

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        TerminalNode terminal_node() const override;

        Node* lookup(std::string_view) override
        {
            return nullptr;
        }

        Status create(std::string_view, NodeType) override
        {
            return Status::not_directory("device node");
        }

        Status chmod(u32) override
        {
            return Status::permission("device nodes are fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("device nodes are fixed");
        }

        [[nodiscard]] Kind kind() const
        {
            return kind_;
        }

    private:
        const DeviceFileSystem& owner_;
        Kind kind_;
    };

    class Directory final : public Node
    {
    public:
        constexpr explicit Directory(DeviceFileSystem& owner)
            : owner_(owner)
        {
        }

        std::string_view name() const override
        {
            return "/";
        }

        Metadata metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::is_directory("device directory");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::is_directory("device directory");
        }

        Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        Result<PathString> directory_path(const Node& root) const override;
        Node* lookup(std::string_view child) override;

        Status create(std::string_view, NodeType) override
        {
            return Status::permission("device directory is fixed");
        }

        Status chmod(u32) override
        {
            return Status::permission("device directory is fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("device directory is fixed");
        }

    private:
        DeviceFileSystem& owner_;
    };

    // /dev/pts lists live pairs. /dev/shm is an empty mount point.
    class Subdirectory final : public Node
    {
    public:
        constexpr explicit Subdirectory(DeviceFileSystem& owner, bool shm = false)
            : owner_(owner)
            , shm_(shm)
        {
        }

        std::string_view name() const override
        {
            return shm_ ? "shm" : "pts";
        }

        Metadata metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::is_directory("device subdirectory");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::is_directory("device subdirectory");
        }

        Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        Result<PathString> directory_path(const Node& root) const override;
        Node* lookup(std::string_view child) override;

        Status create(std::string_view, NodeType) override
        {
            return Status::permission("device subdirectory is fixed");
        }

        Status chmod(u32) override
        {
            return Status::permission("device subdirectory is fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("device subdirectory is fixed");
        }

    private:
        DeviceFileSystem& owner_;
        bool shm_;
    };

    // Mode and ownership live in the scheduler's namespace entry and change
    // through the terminal service (fchmod/fchown and the path routes).
    class PtsDevice final : public Node
    {
    public:
        constexpr PtsDevice(const DeviceFileSystem& owner, u16 index)
            : owner_(owner)
            , index_(index)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;
        Result<Metadata> query_metadata() const override;
        Result<FileBuffer> read(usize, usize) const override;
        Status write(usize, std::span<const std::byte>) override;

        Status truncate(usize) override
        {
            return Status::success();
        }

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        TerminalNode terminal_node() const override;

        Node* lookup(std::string_view) override
        {
            return nullptr;
        }

        Status create(std::string_view, NodeType) override
        {
            return Status::not_directory("device node");
        }

        Status chmod(u32) override
        {
            return Status::permission("pts nodes change through the terminal service");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("pts nodes change through the terminal service");
        }

        [[nodiscard]] PtsEntryView view() const;

    private:
        const DeviceFileSystem& owner_;
        u16 index_;
    };

    // /dev/displayN, /dev/seat0 and /dev/input/eventN: names for seat0's
    // devices; present() asks seat0 whether the device is attached. They are
    // root:root 0600 until the distribution's device policy gives them to the
    // user its compositor runs as; the access record belongs to seat0, so it
    // is one per device, not one per device filesystem.
    class SeatDevice final : public Node
    {
    public:
        constexpr SeatDevice(const DeviceFileSystem& owner, DisplayNode node)
            : owner_(owner)
            , node_(node)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::unsupported("display nodes are served by the native runtime");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::unsupported("display nodes are served by the native runtime");
        }

        Status truncate(usize) override
        {
            return Status::success();
        }

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        DisplayNode display_node() const override
        {
            return node_;
        }

        Node* lookup(std::string_view) override
        {
            return nullptr;
        }

        Status create(std::string_view, NodeType) override
        {
            return Status::not_directory("device node");
        }

        // Owner and mode are access policy the distribution sets: only root
        // changes them, through the checked chmod and chown calls.
        Status chmod(u32) override
        {
            return Status::permission("seat nodes change through the checked calls");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("seat nodes change through the checked calls");
        }

        ModeChangeResult change_mode(u32 mode, user::Credentials caller) override;
        ModeChangeResult change_owner(u32 uid, u32 gid, user::Credentials caller) override;
        [[nodiscard]] bool present() const;

    private:
        const DeviceFileSystem& owner_;
        DisplayNode node_;
    };

    // /dev/input: one entry per attached input device.
    class InputDirectory final : public Node
    {
    public:
        constexpr explicit InputDirectory(DeviceFileSystem& owner)
            : owner_(owner)
        {
        }

        std::string_view name() const override
        {
            return "input";
        }

        Metadata metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::is_directory("input directory");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::is_directory("input directory");
        }

        Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        Result<PathString> directory_path(const Node& root) const override;
        Node* lookup(std::string_view child) override;

        Status create(std::string_view, NodeType) override
        {
            return Status::permission("input directory is fixed");
        }

        Status chmod(u32) override
        {
            return Status::permission("input directory is fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("input directory is fixed");
        }

        [[nodiscard]] bool present() const;

    private:
        DeviceFileSystem& owner_;
    };

    // A module's character device node; the module file table answers.
    class ModuleNode final : public Node
    {
    public:
        constexpr ModuleNode(const DeviceFileSystem& owner, u16 index)
            : owner_(owner)
            , index_(index)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;
        Result<Metadata> query_metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::unsupported("module device nodes are served through their module file");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::unsupported("module device nodes are served through their module file");
        }

        Status truncate(usize) override
        {
            return Status::success();
        }

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        ModuleDevice module_device() const override;

        Node* lookup(std::string_view) override
        {
            return nullptr;
        }

        Status create(std::string_view, NodeType) override
        {
            return Status::not_directory("device node");
        }

        Status chmod(u32) override
        {
            return Status::permission("device nodes are fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("device nodes are fixed");
        }

        ModeChangeResult change_mode(u32 mode, user::Credentials caller) override;
        ModeChangeResult change_owner(u32 uid, u32 gid, user::Credentials caller) override;
        [[nodiscard]] i32 directory() const;

    private:
        const DeviceFileSystem& owner_;
        u16 index_;
    };

    // A directory of module nodes (/dev/dri), present while it holds one.
    class ModuleDirectory final : public Node
    {
    public:
        constexpr ModuleDirectory(DeviceFileSystem& owner, u16 index)
            : owner_(owner)
            , index_(index)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;

        Result<FileBuffer> read(usize, usize) const override
        {
            return Status::is_directory("device directory");
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::is_directory("device directory");
        }

        Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;

        const void* filesystem_identity() const override
        {
            return &owner_;
        }

        Result<PathString> directory_path(const Node& root) const override;
        Node* lookup(std::string_view child) override;

        Status create(std::string_view, NodeType) override
        {
            return Status::permission("device directory is fixed");
        }

        Status chmod(u32) override
        {
            return Status::permission("device directory is fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("device directory is fixed");
        }

    private:
        DeviceFileSystem& owner_;
        u16 index_;
    };

    std::array<Device, link_count> links_{
        Device{*this, Kind::fd},
        Device{*this, Kind::standard_input},
        Device{*this, Kind::standard_output},
        Device{*this, Kind::standard_error}
    };
    Directory root_;
    Subdirectory pts_root_, shm_root_;
    InputDirectory input_root_;
    std::array<Device, device_count> devices_;
    std::array<PtsDevice, pts_capacity> pts_;
    std::array<SeatDevice, display_node_capacity> displays_;
    std::array<SeatDevice, input_node_capacity> inputs_;
    SeatDevice seat_;
    std::array<ModuleNode, ModuleFileTable::node_capacity> module_nodes_;
    std::array<ModuleDirectory, ModuleFileTable::directory_capacity> module_directories_;
    TerminalNamespace* terminals_{};
    ModuleFileTable* modules_{&kernel_module_files};
};
} // namespace ok::fs
