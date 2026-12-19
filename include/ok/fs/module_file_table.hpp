#pragma once

// The kernel's module file table (docs/modules/module-files.md): character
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
#include "ok/core/module_files.hpp"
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
    ModuleFileOperations *operations{};
    void *driver_data{};
    u32 open_files{};
    bool has_sysfs{};
    ModuleSysfsDevice sysfs{};
};
} // namespace ok

namespace ok::fs
{
inline constexpr usize module_slot_capacity = 16; // The native module loader's table.
inline constexpr usize module_name_capacity = 32;

// The wait channel key (ThreadWaitReason::device_read) of a module file.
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
    if (name.empty() || name.size() >= module_name_capacity || name == "." || name == "..") return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
              c == '-'))
            return false;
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
    static constexpr usize file_capacity = 128;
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
        u32 mode{};
        i32 directory{-1};
        FixedString<module_name_capacity> name{};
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
        std::array<FixedString<module_name_capacity>, node_capacity> names{};    // Last path component.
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
    ModuleFileTable(const ModuleFileTable &) = delete;
    ModuleFileTable &operator=(const ModuleFileTable &) = delete;

    // ---- Regions and nodes (row 12) -------------------------------------
    Result<ModuleCharRegion *> register_region(u16 owner, u32 major, u32 first_minor, u32 count, std::string_view name,
                                               ModuleFileOperations &operations, void *driver_data);
    Status unregister_region(u16 owner, ModuleCharRegion *region);
    [[nodiscard]] Result<u32> region_major(const ModuleCharRegion *region) const;
    Status add_node(u16 owner, ModuleCharRegion *region, u32 minor, std::string_view path, u32 mode);
    Status remove_node(u16 owner, ModuleCharRegion *region, u32 minor);
    Status set_sysfs(u16 owner, ModuleCharRegion *region, const ModuleSysfsDevice &device);

    // ---- The device filesystem's view --------------------------------------
    [[nodiscard]] NodeView node(u16 index) const;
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
    // open description's). `flags`: access mode and O_NONBLOCK.
    Result<sched::ModuleFileHandle> open_node(u16 node, u32 flags, const ModuleCall &call);
    // An anonymous file holding one reference for its module.
    Result<ModuleFile *> create_anonymous(u16 owner, ModuleFileOperations &operations, void *private_data, u32 flags,
                                          std::string_view name);
    // A reference on a live file; the pointer stays valid until it is put.
    Result<ModuleFile *> acquire(sched::ModuleFileHandle handle);
    Status reference(ModuleFile *file);
    // Drops a reference; the last calls release (no lock held) and frees the
    // record.
    Status put(ModuleFile *file);
    Status put(sched::ModuleFileHandle handle);
    [[nodiscard]] Result<sched::ModuleFileHandle> handle_of(const ModuleFile *file) const;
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
    using Lock = smp::FineLock<smp::LockRank::module_files>;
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
        u16 region{no_region};
        u32 minor{};
        u32 mode{};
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

    ModuleCharRegion *region_record(const ModuleCharRegion *region, u16 owner);
    FileRecord *file_record(const ModuleFile *file);
    const FileRecord *file_record(const ModuleFile *file) const;
    FileRecord *file_record(sched::ModuleFileHandle handle);
    FileRecord *allocate_file();
    usize root_entries() const;
    void remove_node_locked(usize index);
    Status finish_put(FileRecord &record, bool last);

    mutable Lock lock_{};
    u32 next_generation_{1};
    std::array<ModuleCharRegion, region_capacity> regions_{};
    std::array<NodeRecord, node_capacity> nodes_{};
    std::array<DirectoryRecord, directory_capacity> directories_{};
    std::array<FileRecord, file_capacity> files_{};
    std::array<SlotRecord, module_slot_capacity> slots_{};
    Statistics statistics_{};
};

// The kernel's table (src/fs/module_file_table.cpp).
extern ModuleFileTable kernel_module_files;
} // namespace ok::fs

namespace ok::posix
{
class PosixService;
}
namespace ok::sched
{
class SchedulerState;
}
namespace ok
{
// Names the POSIX service and scheduler the module file exports use for the
// calling process's descriptors and wakes (Kernel::boot).
void bind_module_files(posix::PosixService &posix, sched::SchedulerState &scheduler);
} // namespace ok
