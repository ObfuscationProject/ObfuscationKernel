#pragma once

// The kernel's module file table (docs/modules/module-files.md), header-inline: character
// device regions registered by native modules, the /dev nodes naming their
// minors, and module files (character device opens and anonymous files) with
// their reference counts. One instance (kernel_module_files) serves the
// device filesystem, the sysfs device part, POSIX open, the scheduler's
// description release and the module exports; hosted models make their own.
//
// Every record is named by slot and generation. The `module_files` lock
// (rank 45, class A) guards the tables and is a leaf: module operations are
// always called after it is dropped.

#include "ok/core/fixed.hpp"
#include "ok/core/kernel_state.hpp"
#include "ok/core/module_files.hpp"
#include "ok/fs/display_node.hpp"
#include "ok/fs/mode_change.hpp"
#include "ok/fs/mode_policy.hpp"
#include "ok/fs/module_device.hpp"
#include "ok/sched/module_file_handle.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace ok
{
// A registered character device region (opaque to modules).
struct ModuleCharRegion
{
    bool used{};
    u32 generation{};
    u16 owner{};
    u32 major{};
    u32 first_minor{};
    u32 count{};
    std::string_view name{};
    ModuleFileOperations* operations{};
    void* driver_data{};
    u32 open_files{};
    bool has_sysfs{};
    ModuleSysfsDevice sysfs{};
};
} // namespace ok

namespace ok::fs
{
inline constexpr usize module_slot_capacity = 16; // The native module loader's table.
// The owner of the kernel's own regions and files.
inline constexpr u16 kernel_file_slot = module_slot_capacity;
// The files that a driver domain serves.
inline constexpr u16 domain_file_slot = kernel_file_slot + 1;
inline constexpr u32 audio_major = 10, audio_minor = 244;
inline constexpr u32 events_major = 10, events_minor = 245;
inline constexpr usize module_name_capacity = 32;

// The wait channel key (ThreadWaitReason::device_read) of a module file.
// The inode fstat reports for every anonymous module file (anon_inode style).
inline constexpr u64 anonymous_module_file_inode = 0x0a110000;

[[nodiscard]] constexpr u64 module_file_wait_key(sched::ModuleFileHandle handle)
{
    return (u64{0x4d46} << 48) | (u64{handle.generation} << 16) | handle.slot;
}

// Majors the kernel's own nodes use; a module may not register them.
[[nodiscard]] constexpr bool kernel_owned_major(u32 major)
{
    return major == 1 || major == 4 || major == 5 || major == 10 || major == 13 || major == 136 || major == 240;
}

// A path component of a module node: 1 to 31 bytes of [A-Za-z0-9_.-], not
// "." or "..".
[[nodiscard]] constexpr bool module_node_component(std::string_view name)
{
    if (name.empty() || name.size() >= module_name_capacity || name == "." || name == "..")
    {
        return false;
    }
    for (const char c : name)
    {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.'
              || c == '-'))
        {
            return false;
        }
    }
    return true;
}

static_assert(module_node_component("renderD128") && !module_node_component("") && !module_node_component(".."));
static_assert(!module_node_component("a/b") && !module_node_component("card 0"));

class ModuleFileTable final
{
public:
    static constexpr usize region_capacity = 8;
    static constexpr usize node_capacity = 16;
    static constexpr usize directory_capacity = 4;
    static constexpr usize module_file_capacity = 128;
    static constexpr usize kernel_file_capacity = 256;
    static constexpr usize ordinary_window_files = 220;
    static constexpr usize domain_file_capacity = 256;
    static constexpr usize file_capacity = module_file_capacity + kernel_file_capacity + domain_file_capacity;
    // Top-level /dev entries the table may add: nodes without a directory
    // plus directories.
    static constexpr usize root_entry_capacity = 8;
    static constexpr u16 no_region = 0xffffu;

    // A copy of one node, read under the lock.
    struct NodeView
    {
        bool used{};
        u16 region{no_region};
        u32 major{};
        u32 minor{};
        u32 mode{}, uid{}, gid{};
        i32 directory{-1};
        FixedString<module_name_capacity> name{};
        u32 generation{};
    };

    struct DirectoryView
    {
        bool used{};
        FixedString<module_name_capacity> name{};
    };

    // A copy of one region's sysfs description and node names (row 16).
    struct SysfsView
    {
        bool used{};
        u32 major{};
        ModuleSysfsDevice device{};
        usize nodes{};
        std::array<u32, node_capacity> minors{};
        std::array<FixedString<module_name_capacity>, node_capacity> names{};     // Last path component.
        std::array<FixedString<2 * module_name_capacity>, node_capacity> paths{}; // DEVNAME, "dri/card0".
    };

    // One region's description alone (the sysfs device part reads it often).
    struct SysfsRegion
    {
        bool used{};
        u32 major{};
        ModuleSysfsDevice device{};
    };

    struct Statistics
    {
        usize regions{}, nodes{}, files{}, opens{}, anonymous{}, releases{}, refused_opens{};
    };

    constexpr ModuleFileTable() = default;
    ModuleFileTable(const ModuleFileTable&) = delete;
    ModuleFileTable& operator=(const ModuleFileTable&) = delete;

    // ---- Regions and nodes (row 12) -------------------------------------
    Result<ModuleCharRegion*> register_region(
        u16 owner,
        u32 major,
        u32 first_minor,
        u32 count,
        std::string_view name,
        ModuleFileOperations& operations,
        void* driver_data
    );
    Status unregister_region(u16 owner, ModuleCharRegion* region);
    [[nodiscard]] Result<u32> region_major(const ModuleCharRegion* region) const;
    Status add_node(u16 owner, ModuleCharRegion* region, u32 minor, std::string_view path, u32 mode);
    Status remove_node(u16 owner, ModuleCharRegion* region, u32 minor);
    Status set_sysfs(u16 owner, ModuleCharRegion* region, const ModuleSysfsDevice& device);

    // ---- The device filesystem's view --------------------------------------
    [[nodiscard]] NodeView node(u16 index) const;
    ModeChangeResult change_audio_access(
        u16 index,
        user::Credentials caller,
        std::optional<u32> mode,
        u32 uid,
        u32 gid
    );
    [[nodiscard]] DirectoryView directory(u16 index) const;
    // Names in stable table storage (they change only when the node goes).
    [[nodiscard]] std::string_view node_name(u16 index) const;
    [[nodiscard]] std::string_view directory_name(u16 index) const;
    // The node slot of /dev/NAME (directory -1) or /dev/DIR/NAME.
    [[nodiscard]] std::optional<u16> find_node(i32 directory, std::string_view name) const;
    [[nodiscard]] std::optional<u16> find_directory(std::string_view name) const;
    // ---- The sysfs view (row 16) ---------------------------------------------
    [[nodiscard]] SysfsView sysfs(u16 region) const;
    [[nodiscard]] SysfsRegion sysfs_region(u16 region) const;
    // "major:minor" of a node, in stable table storage (/sys/dev/char names).
    [[nodiscard]] std::string_view node_number(u16 index) const;
    // The region and node of a character device number, for /sys/dev/char.
    [[nodiscard]] std::optional<u16> region_of_device(u32 major, u32 minor) const;

    // ---- Files (rows 12 and 14) ------------------------------------------------
    // A path open of node `node`: allocates the file, calls the region's open
    // with no lock held and returns the file with one reference (the caller's
    // open description's). `flags`: access mode and O_NONBLOCK. `generation`:
    // the node the caller checked, refused once the slot has another (0: any).
    Result<sched::ModuleFileHandle> open_node(u16 node, u32 flags, const ModuleCall& call, u32 generation = 0);
    // An anonymous file holding one reference for its module.
    Result<ModuleFile*> create_anonymous(
        u16 owner,
        ModuleFileOperations& operations,
        void* private_data,
        u32 flags,
        std::string_view name
    );
    // A reference on a live file; the pointer stays valid until it is put.
    Result<ModuleFile*> acquire(sched::ModuleFileHandle handle);
    Status reference(ModuleFile* file);
    // Drops a reference; the last calls release (no lock held) and frees the
    // record.
    Status put(ModuleFile* file);
    Status put(sched::ModuleFileHandle handle);
    [[nodiscard]] Result<sched::ModuleFileHandle> handle_of(const ModuleFile* file) const;
    [[nodiscard]] Result<u32> references(sched::ModuleFileHandle handle) const;
    // The file's name (anonymous files) or its region's.
    [[nodiscard]] std::string_view name(sched::ModuleFileHandle handle) const;

    // ---- Module lifetime ------------------------------------------------------
    // Refuses (busy) while the module has a live file; otherwise no open,
    // registration or creation for the module starts until end_unload.
    Status begin_unload(u16 slot);
    void end_unload(u16 slot);
    [[nodiscard]] usize regions_of(u16 slot) const;
    [[nodiscard]] usize files_of(u16 slot) const;

    [[nodiscard]] Statistics statistics() const;

private:
    // A RankedSpinLock on every profile, so the table's layout does not
    // follow OK_ARCH_SMP_START.
    using Lock = smp::RankedSpinLock<smp::LockRank::module_files>;
    using Guard = Lock::Guard;

    struct FileRecord
    {
        ModuleFile file{}; // First: modules hold its address.
        bool used{};
        bool releasing{};
        u32 generation{};
        u16 owner{};
        u16 region{no_region};
        u32 references{};
        std::string_view name{};
    };

    struct NodeRecord
    {
        bool used{};
        u32 generation{};
        u16 region{no_region};
        u32 minor{};
        u32 mode{}, uid{}, gid{};
        i32 directory{-1};
        FixedString<module_name_capacity> name{};
        FixedString<16> number{};
    };

    struct DirectoryRecord
    {
        u32 nodes{};
        FixedString<module_name_capacity> name{};
    };

    struct SlotRecord
    {
        u32 files{};
        u32 regions{};
        bool unloading{};
    };

    ModuleCharRegion* region_record(const ModuleCharRegion* region, u16 owner);
    FileRecord* file_record(const ModuleFile* file);
    const FileRecord* file_record(const ModuleFile* file) const;
    FileRecord* file_record(sched::ModuleFileHandle handle);
    FileRecord* allocate_file(u16 owner);
    u32 take_generation(); // Never 0.
    usize root_entries() const;
    void remove_node_locked(usize index);
    Status finish_put(FileRecord& record, bool last);

    mutable Lock lock_{};
    u32 next_generation_{1};
    std::array<ModuleCharRegion, region_capacity> regions_{};
    std::array<NodeRecord, node_capacity> nodes_{};
    std::array<DirectoryRecord, directory_capacity> directories_{};
    std::array<FileRecord, file_capacity> files_{};
    std::array<SlotRecord, module_slot_capacity + 2> slots_{};
    Statistics statistics_{};
};

// The kernel's table. Header-inline kernel state (ok/core/kernel_state.hpp),
// so every kernel unit and hosted model that uses the table has it.
OK_KERNEL_STATE ModuleFileTable kernel_module_files OK_KERNEL_STATE_INIT({});

namespace module_file_detail
{
inline constexpr u32 access_mask = 3U;
inline constexpr u32 nonblock = 0x0800U; // OK_O_NONBLOCK
inline constexpr u32 dynamic_first = 254, dynamic_last = 234;

// "NAME" or "DIR/NAME".
struct NodePath
{
    std::string_view directory{};
    std::string_view name{};
    bool valid{};
};

inline NodePath split(std::string_view path)
{
    const auto slash = path.find('/');
    if (slash == std::string_view::npos)
    {
        return {{}, path, module_node_component(path)};
    }
    const auto directory = path.substr(0, slash), name = path.substr(slash + 1);
    return {directory, name, module_node_component(directory) && module_node_component(name)};
}
} // namespace module_file_detail

using module_file_detail::NodePath;

inline ModuleCharRegion* ModuleFileTable::region_record(const ModuleCharRegion* region, u16 owner)
{
    for (auto& record : regions_)
    {
        if (&record == region && record.used && record.owner == owner)
        {
            return &record;
        }
    }
    return nullptr;
}

inline ModuleFileTable::FileRecord* ModuleFileTable::file_record(const ModuleFile* file)
{
    return const_cast<FileRecord*>(static_cast<const ModuleFileTable*>(this)->file_record(file));
}

inline const ModuleFileTable::FileRecord* ModuleFileTable::file_record(const ModuleFile* file) const
{
    const auto address = reinterpret_cast<uptr>(file), base = reinterpret_cast<uptr>(files_.data());
    if (address < base || address >= base + sizeof(files_) || (address - base) % sizeof(FileRecord))
    {
        return nullptr;
    }
    const auto& record = files_[(address - base) / sizeof(FileRecord)];
    return record.used ? &record : nullptr;
}

inline ModuleFileTable::FileRecord* ModuleFileTable::file_record(sched::ModuleFileHandle handle)
{
    if (!handle || handle.slot >= files_.size())
    {
        return nullptr;
    }
    auto& record = files_[handle.slot];
    return record.used && record.generation == handle.generation ? &record : nullptr;
}

inline u32 ModuleFileTable::take_generation()
{
    const u32 taken = next_generation_++;
    if (!next_generation_)
    {
        next_generation_ = 1;
    }
    return taken;
}

inline ModuleFileTable::FileRecord* ModuleFileTable::allocate_file(u16 owner)
{
    const usize kernel = slots_[kernel_file_slot].files, domain = slots_[domain_file_slot].files;
    if (owner == kernel_file_slot   ? kernel == kernel_file_capacity
        : owner == domain_file_slot ? domain == domain_file_capacity
                                    : statistics_.files - kernel - domain == module_file_capacity)
    {
        return nullptr;
    }
    for (auto& record : files_)
    {
        if (!record.used)
        {
            record = {};
            record.used = true;
            record.generation = take_generation();
            return &record;
        }
    }
    return nullptr;
}

inline usize ModuleFileTable::root_entries() const
{
    usize count = 0;
    for (const auto& node : nodes_)
    {
        count += node.used && node.directory < 0;
    }
    for (const auto& directory : directories_)
    {
        count += directory.nodes != 0;
    }
    return count;
}

inline Result<ModuleCharRegion*> ModuleFileTable::register_region(
    u16 owner,
    u32 major,
    u32 first_minor,
    u32 count,
    std::string_view name,
    ModuleFileOperations& operations,
    void* driver_data
)
{
    if (owner >= slots_.size())
    {
        return Status::denied("region owner is not a module slot");
    }
    if (count == 0 || count > 256 || first_minor > 0xfffffU - count + 1)
    {
        return Status::invalid_argument("a region holds 1 to 256 minors");
    }
    const bool window = owner == kernel_file_slot && major == window_major && first_minor == window_minor && count == 1;
    const bool audio = owner == kernel_file_slot && major == audio_major && first_minor == audio_minor && count == 1;
    const bool events = owner == kernel_file_slot && major == events_major && first_minor == events_minor && count == 1;
    if (!window && !audio && !events && (major > 511 || kernel_owned_major(major)))
    {
        return Status::denied("major is not available to modules");
    }
    if (name.empty() || name.size() >= module_name_capacity)
    {
        return Status::invalid_argument("region name length");
    }
    const Guard guard(lock_);
    if (slots_[owner].unloading)
    {
        return Status::busy("module is unloading");
    }
    const auto overlaps = [&](u32 candidate)
    {
        for (const auto& region : regions_)
        {
            if (region.used && region.major == candidate && first_minor < region.first_minor + region.count
                && region.first_minor < first_minor + count)
            {
                return true;
            }
        }
        return false;
    };
    if (major == 0)
    {
        for (u32 candidate = module_file_detail::dynamic_first; candidate >= module_file_detail::dynamic_last && !major;
             --candidate)
        {
            if (kernel_owned_major(candidate))
            {
                continue;
            }
            bool taken = false;
            for (const auto& region : regions_)
            {
                taken |= region.used && region.major == candidate;
            }
            if (!taken)
            {
                major = candidate;
            }
        }
        if (!major)
        {
            return Status::no_space("no dynamic character major is free");
        }
    }
    else if (overlaps(major))
    {
        return Status::already_exists("the minor range overlaps a registered region");
    }
    for (auto& region : regions_)
    {
        if (!region.used)
        {
            region = {};
            region.used = true;
            region.generation = take_generation();
            region.owner = owner;
            region.major = major;
            region.first_minor = first_minor;
            region.count = count;
            region.name = name;
            region.operations = &operations;
            region.driver_data = driver_data;
            ++slots_[owner].regions;
            ++statistics_.regions;
            return &region;
        }
    }
    return Status::overflow("module character region table is full");
}

inline void ModuleFileTable::remove_node_locked(usize index)
{
    auto& node = nodes_[index];
    if (node.directory >= 0)
    {
        --directories_[static_cast<usize>(node.directory)].nodes;
    }
    node = {};
    --statistics_.nodes;
}

inline Status ModuleFileTable::unregister_region(u16 owner, ModuleCharRegion* region)
{
    const Guard guard(lock_);
    auto* record = region_record(region, owner);
    if (!record)
    {
        return Status::invalid_argument("not a region of this module");
    }
    if (record->open_files)
    {
        return Status::busy("a file of the region is open");
    }
    const auto index = static_cast<u16>(record - regions_.data());
    for (usize node = 0; node < nodes_.size(); ++node)
    {
        if (nodes_[node].used && nodes_[node].region == index)
        {
            remove_node_locked(node);
        }
    }
    *record = {};
    --slots_[owner].regions;
    --statistics_.regions;
    return Status::success();
}

inline Result<u32> ModuleFileTable::region_major(const ModuleCharRegion* region) const
{
    const Guard guard(lock_);
    for (const auto& record : regions_)
    {
        if (&record == region && record.used)
        {
            return record.major;
        }
    }
    return Status::invalid_argument("not a registered region");
}

inline Status ModuleFileTable::add_node(u16 owner, ModuleCharRegion* region, u32 minor, std::string_view path, u32 mode)
{
    const auto parts = module_file_detail::split(path);
    if (!parts.valid)
    {
        return Status::invalid_argument("node path is NAME or DIR/NAME of [A-Za-z0-9_.-]");
    }
    const Guard guard(lock_);
    auto* record = region_record(region, owner);
    if (!record)
    {
        return Status::invalid_argument("not a region of this module");
    }
    if (minor < record->first_minor || minor - record->first_minor >= record->count)
    {
        return Status::invalid_argument("minor is outside the region");
    }
    const bool audio = record->major == audio_major && minor == audio_minor;
    if (audio != (path == "audio0") || parts.directory == "audio0")
    {
        return Status::denied("audio0 is reserved for kernel playback");
    }
    const auto index = static_cast<u16>(record - regions_.data());
    i32 directory = -1;
    bool new_directory = false;
    if (!parts.directory.empty())
    {
        for (usize d = 0; d < directories_.size(); ++d)
        {
            if (directories_[d].nodes && directories_[d].name.view() == parts.directory)
            {
                directory = static_cast<i32>(d);
            }
        }
        if (directory < 0)
        {
            for (usize d = 0; d < directories_.size() && directory < 0; ++d)
            {
                if (!directories_[d].nodes)
                {
                    directory = static_cast<i32>(d);
                }
            }
            if (directory < 0)
            {
                return Status::overflow("module node directory table is full");
            }
            new_directory = true;
        }
    }
    for (const auto& node : nodes_)
    {
        if (!node.used)
        {
            continue;
        }
        if (node.region == index && node.minor == minor)
        {
            return Status::already_exists("the minor has a node");
        }
        const bool same_directory =
            parts.directory.empty()
                ? node.directory < 0
                : node.directory >= 0
                      && directories_[static_cast<usize>(node.directory)].name.view() == parts.directory;
        if (same_directory && node.name.view() == parts.name)
        {
            return Status::already_exists("the path has a node");
        }
        // A top-level node may not take a directory's name, nor the reverse.
        if (node.directory < 0 && (node.name.view() == parts.directory))
        {
            return Status::already_exists("path is a node");
        }
        if (parts.directory.empty() && node.directory >= 0
            && directories_[static_cast<usize>(node.directory)].name.view() == parts.name)
        {
            return Status::already_exists("path is a directory");
        }
    }
    if ((parts.directory.empty() || new_directory) && root_entries() >= root_entry_capacity)
    {
        return Status::overflow("too many top-level module nodes");
    }
    for (auto& node : nodes_)
    {
        if (!node.used)
        {
            if (directory >= 0)
            {
                auto& entry = directories_[static_cast<usize>(directory)];
                if (new_directory && !entry.name.assign(parts.directory))
                {
                    return Status::invalid_argument("directory name");
                }
                ++entry.nodes;
            }
            node.used = true;
            node.generation = take_generation();
            node.region = index;
            node.minor = minor;
            node.mode = mode & 0777U;
            node.directory = directory;
            static_cast<void>(node.name.assign(parts.name));
            node.number = {};
            const auto decimal = [&](u32 value)
            {
                char digits[10];
                usize count = 0;
                do
                {
                    digits[count++] = static_cast<char>('0' + value % 10);
                } while ((value /= 10) != 0);
                while (count)
                {
                    static_cast<void>(node.number.append(digits[--count]));
                }
            };
            decimal(record->major);
            static_cast<void>(node.number.append(':'));
            decimal(minor);
            ++statistics_.nodes;
            return Status::success();
        }
    }
    return Status::overflow("module node table is full");
}

inline Status ModuleFileTable::remove_node(u16 owner, ModuleCharRegion* region, u32 minor)
{
    const Guard guard(lock_);
    auto* record = region_record(region, owner);
    if (!record)
    {
        return Status::invalid_argument("not a region of this module");
    }
    const auto index = static_cast<u16>(record - regions_.data());
    for (usize node = 0; node < nodes_.size(); ++node)
    {
        if (nodes_[node].used && nodes_[node].region == index && nodes_[node].minor == minor)
        {
            remove_node_locked(node);
            return Status::success();
        }
    }
    return Status::not_found("the minor has no node");
}

inline Status ModuleFileTable::set_sysfs(u16 owner, ModuleCharRegion* region, const ModuleSysfsDevice& device)
{
    const bool pci = device.bus == ModuleBus::pci;
    if (device.bus != ModuleBus::pci && device.bus != ModuleBus::virtio && device.bus != ModuleBus::platform)
    {
        return Status::invalid_argument("unknown bus");
    }
    if (device.name.empty() || device.name.size() >= module_name_capacity
        || (!pci && !module_node_component(device.name)) || device.driver.size() >= module_name_capacity
        || (!device.driver.empty() && !module_node_component(device.driver)))
    {
        return Status::invalid_argument("device or driver name");
    }
    if (pci)
    {
        // "dddd:bb:ss.f", hex digits.
        const auto name = device.name;
        const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
        if (name.size() != 12 || name[4] != ':' || name[7] != ':' || name[10] != '.')
        {
            return Status::invalid_argument("PCI slot name is dddd:bb:ss.f");
        }
        for (usize i = 0; i < name.size(); ++i)
        {
            if (i != 4 && i != 7 && i != 10 && !hex(name[i]))
            {
                return Status::invalid_argument("PCI slot name digits");
            }
        }
    }
    const Guard guard(lock_);
    auto* record = region_record(region, owner);
    if (!record)
    {
        return Status::invalid_argument("not a region of this module");
    }
    for (const auto& other : regions_)
    {
        if (&other != record && other.used && other.has_sysfs && other.sysfs.name == device.name)
        {
            return Status::already_exists("another region describes this device");
        }
    }
    record->sysfs = device;
    record->has_sysfs = true;
    return Status::success();
}

inline ModuleFileTable::NodeView ModuleFileTable::node(u16 index) const
{
    if (index >= nodes_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    const auto& node = nodes_[index];
    if (!node.used)
    {
        return {};
    }
    const auto& region = regions_[node.region];
    return {
        true,
        node.region,
        region.major,
        node.minor,
        node.mode,
        node.uid,
        node.gid,
        node.directory,
        node.name,
        node.generation
    };
}

inline ModeChangeResult ModuleFileTable::change_audio_access(
    u16 index,
    user::Credentials caller,
    std::optional<u32> mode,
    u32 uid,
    u32 gid
)
{
    const Guard guard(lock_);
    if (index >= nodes_.size() || !nodes_[index].used)
    {
        return ModeChangeResult::unavailable();
    }
    auto& node = nodes_[index];
    const auto& region = regions_[node.region];
    if (region.owner != kernel_file_slot || region.major != audio_major || node.minor != audio_minor)
    {
        return ModeChangeResult::unavailable();
    }
    if (caller.euid != user::root_uid)
    {
        return ModeChangeResult::failure(Status::permission("only root changes audio access"));
    }
    if (mode)
    {
        node.mode = *mode & 0777U;
    }
    else
    {
        const auto decision = owner_change_policy(node.uid, node.gid, node.mode, uid, gid, caller);
        node.uid = decision.uid;
        node.gid = decision.gid;
    }
    return ModeChangeResult::applied();
}

inline ModuleFileTable::DirectoryView ModuleFileTable::directory(u16 index) const
{
    if (index >= directories_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    return directories_[index].nodes ? DirectoryView{true, directories_[index].name} : DirectoryView{};
}

inline std::string_view ModuleFileTable::node_name(u16 index) const
{
    if (index >= nodes_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    return nodes_[index].used ? nodes_[index].name.view() : std::string_view{};
}

inline std::string_view ModuleFileTable::directory_name(u16 index) const
{
    if (index >= directories_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    return directories_[index].nodes ? directories_[index].name.view() : std::string_view{};
}

inline std::optional<u16> ModuleFileTable::find_node(i32 directory, std::string_view name) const
{
    const Guard guard(lock_);
    for (usize index = 0; index < nodes_.size(); ++index)
    {
        if (nodes_[index].used && nodes_[index].directory == directory && nodes_[index].name.view() == name)
        {
            return static_cast<u16>(index);
        }
    }
    return std::nullopt;
}

inline std::optional<u16> ModuleFileTable::find_directory(std::string_view name) const
{
    const Guard guard(lock_);
    for (usize index = 0; index < directories_.size(); ++index)
    {
        if (directories_[index].nodes && directories_[index].name.view() == name)
        {
            return static_cast<u16>(index);
        }
    }
    return std::nullopt;
}

inline ModuleFileTable::SysfsView ModuleFileTable::sysfs(u16 region) const
{
    SysfsView view{};
    if (region >= regions_.size())
    {
        return view;
    }
    const Guard guard(lock_);
    const auto& record = regions_[region];
    if (!record.used || !record.has_sysfs)
    {
        return view;
    }
    view.used = true;
    view.major = record.major;
    view.device = record.sysfs;
    for (const auto& node : nodes_)
    {
        if (!node.used || node.region != region)
        {
            continue;
        }
        const auto at = view.nodes++;
        view.minors[at] = node.minor;
        view.names[at] = node.name;
        if (node.directory >= 0)
        {
            static_cast<void>(view.paths[at].assign(directories_[static_cast<usize>(node.directory)].name.view()));
            static_cast<void>(view.paths[at].append("/"));
        }
        static_cast<void>(view.paths[at].append(node.name.view()));
    }
    return view;
}

inline ModuleFileTable::SysfsRegion ModuleFileTable::sysfs_region(u16 region) const
{
    if (region >= regions_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    const auto& record = regions_[region];
    if (!record.used || !record.has_sysfs)
    {
        return {};
    }
    return {true, record.major, record.sysfs};
}

inline std::string_view ModuleFileTable::node_number(u16 index) const
{
    if (index >= nodes_.size())
    {
        return {};
    }
    const Guard guard(lock_);
    return nodes_[index].used ? nodes_[index].number.view() : std::string_view{};
}

inline std::optional<u16> ModuleFileTable::region_of_device(u32 major, u32 minor) const
{
    const Guard guard(lock_);
    for (usize node = 0; node < nodes_.size(); ++node)
    {
        if (!nodes_[node].used)
        {
            continue;
        }
        const auto& region = regions_[nodes_[node].region];
        if (region.major == major && nodes_[node].minor == minor && region.has_sysfs)
        {
            return nodes_[node].region;
        }
    }
    return std::nullopt;
}

inline Result<sched::ModuleFileHandle> ModuleFileTable::open_node(
    u16 node,
    u32 flags,
    const ModuleCall& call,
    u32 generation
)
{
    if (node >= nodes_.size())
    {
        return Status::no_device("not a module node");
    }
    FileRecord* record{};
    ModuleFileOperations* operations{};
    {
        const Guard guard(lock_);
        const auto& entry = nodes_[node];
        if (!entry.used || !regions_[entry.region].used || (generation && entry.generation != generation))
        {
            ++statistics_.refused_opens;
            return Status::no_device("the module node was withdrawn");
        }
        auto& region = regions_[entry.region];
        if (slots_[region.owner].unloading)
        {
            ++statistics_.refused_opens;
            return Status::no_device("the module is unloading");
        }
        // Reject excess opens before even a temporary slot can displace a service.
        if (region.owner == kernel_file_slot && slots_[kernel_file_slot].files >= ordinary_window_files && call.euid
            && !(call.flags & module_call_window_service))
        {
            return Status::no_space("window service reserve");
        }
        record = allocate_file(region.owner);
        if (!record)
        {
            return Status::system_file_limit("module file table is full");
        }
        operations = region.operations;
        record->owner = region.owner;
        record->region = entry.region;
        record->references = 1;
        record->name = region.name;
        record->file = {
            operations,
            nullptr,
            region.driver_data,
            region.major,
            entry.minor,
            flags & (module_file_detail::access_mask | module_file_detail::nonblock),
            0
        };
        ++region.open_files;
        ++slots_[region.owner].files;
        ++statistics_.files;
    }
    const sched::ModuleFileHandle handle{static_cast<u16>(record - files_.data()), record->generation};
    if (auto status = operations->open(record->file, call); !status)
    {
        // A failed open is not released (Linux calls no release either).
        const Guard guard(lock_);
        --regions_[record->region].open_files;
        --slots_[record->owner].files;
        --statistics_.files;
        *record = {};
        return status;
    }
    {
        const Guard guard(lock_);
        ++statistics_.opens;
    }
    return handle;
}

inline Result<ModuleFile*> ModuleFileTable::create_anonymous(
    u16 owner,
    ModuleFileOperations& operations,
    void* private_data,
    u32 flags,
    std::string_view name
)
{
    if (owner >= slots_.size())
    {
        return Status::denied("file owner is not a module slot");
    }
    if (name.size() >= module_name_capacity)
    {
        return Status::invalid_argument("anonymous file name length");
    }
    const Guard guard(lock_);
    if (slots_[owner].unloading)
    {
        return Status::busy("module is unloading");
    }
    auto* record = allocate_file(owner);
    if (!record)
    {
        return Status::system_file_limit("module file table is full");
    }
    record->owner = owner;
    record->references = 1;
    record->name = name;
    record->file = {
        &operations,
        private_data,
        nullptr,
        0,
        0,
        flags & (module_file_detail::access_mask | module_file_detail::nonblock),
        0
    };
    ++slots_[owner].files;
    ++statistics_.files;
    ++statistics_.anonymous;
    return &record->file;
}

inline Result<ModuleFile*> ModuleFileTable::acquire(sched::ModuleFileHandle handle)
{
    const Guard guard(lock_);
    auto* record = file_record(handle);
    if (!record || record->releasing || !record->references)
    {
        return Status::bad_descriptor("module file is gone");
    }
    ++record->references;
    return &record->file;
}

inline Status ModuleFileTable::reference(ModuleFile* file)
{
    const Guard guard(lock_);
    auto* record = file_record(file);
    if (!record || record->releasing || !record->references)
    {
        return Status::invalid_argument("not a live module file");
    }
    ++record->references;
    return Status::success();
}

inline Status ModuleFileTable::finish_put(FileRecord& record, bool last)
{
    if (!last)
    {
        return Status::success();
    }
    // The last reference: release with no lock held, then free the record.
    record.file.operations->release(record.file);
    const Guard guard(lock_);
    if (record.region != no_region)
    {
        --regions_[record.region].open_files;
    }
    --slots_[record.owner].files;
    --statistics_.files;
    ++statistics_.releases;
    record = {};
    return Status::success();
}

inline Status ModuleFileTable::put(ModuleFile* file)
{
    FileRecord* record{};
    bool last{};
    {
        const Guard guard(lock_);
        record = file_record(file);
        if (!record || record->releasing || !record->references)
        {
            return Status::invalid_argument("not a live module file");
        }
        last = --record->references == 0;
        record->releasing = last;
    }
    return finish_put(*record, last);
}

inline Status ModuleFileTable::put(sched::ModuleFileHandle handle)
{
    FileRecord* record{};
    bool last{};
    {
        const Guard guard(lock_);
        record = file_record(handle);
        if (!record || record->releasing || !record->references)
        {
            return Status::bad_descriptor("module file is gone");
        }
        last = --record->references == 0;
        record->releasing = last;
    }
    return finish_put(*record, last);
}

inline Result<sched::ModuleFileHandle> ModuleFileTable::handle_of(const ModuleFile* file) const
{
    const Guard guard(lock_);
    const auto* record = file_record(file);
    if (!record || record->releasing)
    {
        return Status::invalid_argument("not a live module file");
    }
    return sched::ModuleFileHandle{static_cast<u16>(record - files_.data()), record->generation};
}

inline Result<u32> ModuleFileTable::references(sched::ModuleFileHandle handle) const
{
    const Guard guard(lock_);
    auto* record = const_cast<ModuleFileTable*>(this)->file_record(handle);
    if (!record)
    {
        return Status::not_found("module file is gone");
    }
    return record->references;
}

inline std::string_view ModuleFileTable::name(sched::ModuleFileHandle handle) const
{
    const Guard guard(lock_);
    const auto* record = const_cast<ModuleFileTable*>(this)->file_record(handle);
    return record ? record->name : std::string_view{};
}

inline Status ModuleFileTable::begin_unload(u16 slot)
{
    if (slot >= slots_.size())
    {
        return Status::invalid_argument("not a module slot");
    }
    const Guard guard(lock_);
    if (slots_[slot].files)
    {
        return Status::busy("native module files are open");
    }
    slots_[slot].unloading = true;
    return Status::success();
}

inline void ModuleFileTable::end_unload(u16 slot)
{
    if (slot >= slots_.size())
    {
        return;
    }
    const Guard guard(lock_);
    slots_[slot].unloading = false;
}

inline usize ModuleFileTable::regions_of(u16 slot) const
{
    if (slot >= slots_.size())
    {
        return 0;
    }
    const Guard guard(lock_);
    return slots_[slot].regions;
}

inline usize ModuleFileTable::files_of(u16 slot) const
{
    if (slot >= slots_.size())
    {
        return 0;
    }
    const Guard guard(lock_);
    return slots_[slot].files;
}

inline ModuleFileTable::Statistics ModuleFileTable::statistics() const
{
    const Guard guard(lock_);
    return statistics_;
}
} // namespace ok::fs

namespace ok::posix
{
class PosixService;
} // namespace ok::posix

namespace ok::sched
{
class SchedulerState;
} // namespace ok::sched

namespace ok
{
// The POSIX service and scheduler the module file exports use for the
// calling process's descriptors and wakes (Kernel::boot binds them).
struct ModuleFileBinding
{
    posix::PosixService* posix{};
    sched::SchedulerState* scheduler{};
};

OK_KERNEL_STATE ModuleFileBinding module_file_binding OK_KERNEL_STATE_INIT({});
// Set by the one service that lets calls sleep.
OK_KERNEL_STATE ModuleCallParking module_call_parking OK_KERNEL_STATE_INIT({});

inline void bind_module_files(posix::PosixService& posix, sched::SchedulerState& scheduler)
{
    module_file_binding = {&posix, &scheduler};
}
} // namespace ok
