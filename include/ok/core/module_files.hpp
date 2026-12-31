#pragma once

// Module files, GPU plan stage K2 (docs/modules/module-files.md): character
// devices owned by a module (row 12), copies from and to the calling process
// (row 13), anonymous files (row 14) and the sysfs description of a module
// device (row 16) and driver-backed user mappings (row 15). Every function
// here is a kernel export
// (src/core/module_exports.cpp).
//
// A module implements ModuleFileOperations, one object per kind of file. The
// kernel calls it for path opens of the module's device nodes and for every
// ioctl, read, write and poll on a descriptor naming one of its files, with
// no kernel lock held, in both personalities. Results are a count or zero, or
// a negative errno in Linux's generic numbering (ok/uapi/syscall.h OK_E*).

#include "ok/core/module_abi.hpp"
#include "ok/core/types.hpp"
#include "ok/memory/frames.hpp"
#include "ok/memory/kernel_mappings.hpp"

#include <string_view>

// Row 15 (driver-backed user mappings) is present: ModuleFileOperations has
// mmap, fault, map_open and map_close, and native_module_unmap_mapping_range
// is exported.
#define OK_MODULE_FILE_MAPPINGS 1
// Signals end a module call's interruptible waits, and the kernel restarts a
// call whose operation returned module_restart_syscall (module-files.md
// "Signals").
#define OK_MODULE_FILE_SIGNALS 1

namespace ok
{

class ModuleFileOperations;

// One open of a character device or one anonymous file. The module reads and
// writes the public fields as Linux code uses struct file; the kernel keeps
// its own state elsewhere and finds the record from this address.
struct ModuleFile
{
    ModuleFileOperations* operations;
    void* private_data; // The module's, per open: set by open() or at creation.
    void* driver_data;  // The region's (character devices); null for anonymous files.
    u32 major;          // 0 for anonymous files.
    u32 minor;
    u32 flags; // Access mode (OK_O_RDONLY/WRONLY/RDWR) and OK_O_NONBLOCK as opened.
    u32 reserved;
};

// The process an operation runs for, valid only while the operation runs.
// The user copies and the descriptor calls take it, so they always name the
// calling process.
struct ModuleCall
{
    const void* space; // Opaque: the caller's address space; null for a kernel caller.
    u32 pid;
    u32 tid;
    u32 uid;
    u32 gid;
    u32 euid;
    u32 egid;
    u32 flags; // ModuleCallFlags.
    u32 reserved;
};

enum ModuleCallFlags : u32
{
    module_call_window_service = 4U, // A designated window open, rechecked by the node.
    module_call_linux = 1U,          // The caller runs in the Linux personality.
    module_call_nonblock = 2U,       // The descriptor is O_NONBLOCK.
};

// What an operation (ioctl, read, write) returns when an interruptible wait
// it ran ended with Status::interrupted: Linux's -ERESTARTSYS. The kernel
// restarts the system call when the signal's handler has SA_RESTART or no
// handler runs, and fails it with EINTR otherwise. Return -EINTR where Linux
// code does (mutex_lock_interruptible); no other -ERESTART* value is
// interpreted.
inline constexpr i64 module_restart_syscall = -512;

// For services of the kernel itself: an ioctl or mmap that needs longer sleeps and is dispatched again. It
// returns module_call_parks minus the number of its wait, and takes up its work when it comes back.
// A signal does not end such a sleep. The service learns of it from its next short wait.
struct ModuleCallParking
{
    static constexpr i64 parks = -0x100000;
    static constexpr u64 key = u64{0x52} << 56;
    static constexpr u32 waits = 256;

    // Whether the wait has something to do already.
    bool (*due)(u32 wait);
};

// Linux POLL* bits (the same values as OK_POLL*).
inline constexpr u32 module_poll_in = 0x0001U;
inline constexpr u32 module_poll_pri = 0x0002U;
inline constexpr u32 module_poll_out = 0x0004U;
inline constexpr u32 module_poll_err = 0x0008U;
inline constexpr u32 module_poll_hup = 0x0010U;

// ---- Row 15: driver-backed user mappings ------------------------------------

// An mmap of a module file, as the caller asked: the file offset (DRM's fake
// offset naming a buffer object), the length (whole pages), OK_PROT_* and
// OK_MAP_* (always OK_MAP_SHARED: private mappings are refused before the
// module is asked).
struct ModuleMapRequest
{
    u64 offset;
    u64 length;
    u32 protection;
    u32 flags;
};

// What mmap answers: the object the mapping shows (passed back to fault,
// map_open and map_close, and the key of native_module_unmap_mapping_range)
// and the object page the mapping's first page shows. A read-only one can not be
// made writable by mprotect either (Linux's VM_MAYWRITE cleared); the module
// refuses a writable request itself.
struct ModuleMapping
{
    void* object;
    u64 first_page;
    bool read_only{false};
    bool service_picture{false}; // Only the window node can grant service picture slots.
};

// What fault answers for one page: a module page frame (from
// native_module_allocate_pages; a tail page from native_module_page_of) and
// its caching. The profile grants the closest attribute it can express
// (ok/arch/execution.hpp device_page_attribute). The module keeps the frame
// allocated until it has zapped every mapping of the page
// (native_module_unmap_mapping_range) or the last map_close of the object
// ran: the kernel takes no reference per translation, as Linux's PFN maps.
struct ModuleFault
{
    memory::PhysicalFrame frame;
    memory::MappingAttribute attribute;
};

// What a module file does. Chosen at run time from whatever modules loaded,
// so virtual (a runtime module boundary); every operation but release has a
// default, as in Linux's file_operations.
class ModuleFileOperations
{
public:
    // A path open of one of the region's nodes (never for anonymous files).
    // Sets file.private_data; a failure ends the open with its status.
    virtual Status open(ModuleFile&, const ModuleCall&)
    {
        return Status::success();
    }

    // The last reference went: the last descriptor closed and every module
    // reference was dropped. Called once, with no ModuleCall (it may run at a
    // process's exit or from another process's close). May wait.
    virtual void release(ModuleFile& file) = 0;

    // ioctl with the raw request number and argument word (a user pointer
    // for DRM). May wait in place (module-services.md, rows 8 to 11).
    virtual i64 ioctl(ModuleFile&, const ModuleCall&, u32 /*command*/, uptr /*argument*/)
    {
        return -25;
    } // ENOTTY

    // read and write. The kernel calls read as if the file were
    // non-blocking: return -EAGAIN (-11) when nothing is ready; the kernel
    // parks a blocking caller until native_module_file_wake.
    virtual i64 read(ModuleFile&, const ModuleCall&, uptr /*buffer*/, usize /*size*/, u64& /*position*/)
    {
        return -22; // EINVAL
    }

    virtual i64 write(ModuleFile&, const ModuleCall&, uptr /*buffer*/, usize /*size*/, u64& /*position*/)
    {
        return -22;
    }

    // The ready mask (module_poll_*). Must not wait. `call` is null when the
    // kernel re-reads readiness outside a call (an epoll scan from another
    // process).
    virtual u32 poll(ModuleFile&, const ModuleCall*)
    {
        return module_poll_in | module_poll_out;
    }

    // Row 15. mmap validates the request (the offset names an object, the
    // length fits it) and fills `mapping`; no page is mapped yet. A success
    // means one map_close later for this mapping, even if the kernel then
    // fails to place it. Called with no kernel lock held.
    virtual i64 mmap(ModuleFile&, const ModuleCall&, const ModuleMapRequest&, ModuleMapping&)
    {
        return -19; // ENODEV
    }

    // A process touched object page `page` (the mapping's first_page plus
    // the page's offset in it), or a kernel copy did. Called with no kernel
    // lock held, on any CPU, possibly from several processes at once; may
    // wait (a reservation lock, a buffer move). Fills `fault`; a negative
    // errno ends the access (SIGBUS for the process, EFAULT for a copy).
    virtual i64 fault(ModuleFile&, void* /*object*/, u64 /*page*/, ModuleFault&)
    {
        return -14; // EFAULT
    }

    // A mapping of `object` was duplicated (fork, or a partial munmap split
    // it); each copy is closed on its own.
    virtual void map_open(ModuleFile&, void* /*object*/)
    {
    }

    // A mapping of `object` went (munmap, exit, exec), after its
    // translations were cleared on every CPU. Once per mapping and copy.
    virtual void map_close(ModuleFile&, void* /*object*/)
    {
    }

protected:
    ~ModuleFileOperations() = default;
};

// A registered character device region; opaque to modules.
struct ModuleCharRegion;

// ---- Row 12: character devices --------------------------------------------

// Reserves minors [first_minor, first_minor + count) of `major` (count 1 to
// 256) for `operations`. Major 0 picks a free one from 254 down to 234
// (skipping 240); the kernel's own majors (1, 4, 5, 10, 13, 136, 240) are
// refused. `name` must outlive the region (module rodata does).
Result<ModuleCharRegion*> native_module_register_chrdev(
    const NativeModuleContext& context,
    u32 major,
    u32 first_minor,
    u32 count,
    std::string_view name,
    ModuleFileOperations& operations,
    void* driver_data
);
// Withdraws the region and its nodes; busy while one of its files is open.
Status native_module_unregister_chrdev(const NativeModuleContext& context, ModuleCharRegion* region);
[[nodiscard]] u32 native_module_chrdev_major(const ModuleCharRegion* region);
// Publishes /dev/NAME or /dev/DIR/NAME (one directory level; components of
// 1 to 31 bytes of [A-Za-z0-9_.-]) for one minor of the region.
Status native_module_chrdev_add_node(
    const NativeModuleContext& context,
    ModuleCharRegion* region,
    u32 minor,
    std::string_view path,
    u32 mode
);
Status native_module_chrdev_remove_node(const NativeModuleContext& context, ModuleCharRegion* region, u32 minor);
// Wakes the processes waiting to read or polling the file. Any context but an
// interrupt top half; it takes the wait channel buckets (rank wait_hash, 50)
// and task locks, so no lock ranked at or above wait_hash may be held.
void native_module_file_wake(ModuleFile* file);

// ---- Row 13: user copies ----------------------------------------------------

// Copies from and to the calling process's address space. A byte that is not
// mapped with the needed access, an address outside user space or a wrapped
// range is Status::fault (-EFAULT for the caller). No spin lock may be held
// across a copy.
Status native_module_copy_from_user(const ModuleCall& call, void* destination, uptr source, usize size);
Status native_module_copy_to_user(const ModuleCall& call, uptr destination, const void* source, usize size);
// One naturally aligned value of 1, 2, 4 or 8 bytes (get_user / put_user).
Status native_module_get_user(const ModuleCall& call, uptr source, void* value, usize size);
Status native_module_put_user(const ModuleCall& call, uptr destination, const void* value, usize size);
// Whether the caller may access [address, address + size) now (access_ok). Like
// the copies it first brings in pages the caller has not written yet, so it may
// wait and no spin lock may be held.
[[nodiscard]] bool native_module_user_range(const ModuleCall& call, uptr address, usize size, bool write);

// ---- Row 14: anonymous files ------------------------------------------------

// A file of `operations` not tied to a device, holding one reference for the
// module. `flags`: access mode and OK_O_NONBLOCK. `name` (like
// "[dma-buf]") must outlive the file.
Result<ModuleFile*> native_module_anon_file_create(
    const NativeModuleContext& context,
    ModuleFileOperations& operations,
    void* private_data,
    u32 flags,
    std::string_view name
);
// Installs the file in the caller's descriptor table at the lowest free
// descriptor (OK_O_CLOEXEC in fd_flags sets close-on-exec); the new open
// description takes its own reference. Returns the descriptor.
Result<i32> native_module_file_install(const ModuleCall& call, ModuleFile* file, u32 fd_flags);
// fget: the module file a descriptor of the caller names, with a reference.
// bad_descriptor when it names none; invalid_argument when `expected` is not
// null and the file has other operations.
Result<ModuleFile*> native_module_file_get(const ModuleCall& call, i32 fd, const ModuleFileOperations* expected);
// get_file and fput; the last put, whoever drops it, calls release.
Status native_module_file_reference(ModuleFile* file);
Status native_module_file_put(ModuleFile* file);

// ---- Row 15: driver-backed user mappings ------------------------------------

// unmap_mapping_range: the translations of object pages [first_page,
// first_page + pages) (pages 0: to the end) go from every process that maps
// them, and the next access faults again. Returns once no CPU can reach the
// old frames through them, so the module may then move or free the pages.
// May wait (other CPUs' windows): no spin lock may be held; the module's own
// mutexes may. Never takes a process's mm, so a fault waiting for the module
// cannot deadlock against it.
Status native_module_unmap_mapping_range(const NativeModuleContext& context, void* object, u64 first_page, u64 pages);

// ---- Row 16: sysfs description of a module device ---------------------------

enum class ModuleBus : u8
{
    pci,
    virtio,
    platform,
};

// The parent device of a region's nodes, as libdrm reads it from sysfs.
// Strings must outlive the region.
struct ModuleSysfsDevice
{
    ModuleBus bus;
    std::string_view name;   // PCI slot "0000:00:02.0", or the platform device name.
    std::string_view driver; // "virtio_gpu".
    u16 vendor;
    u16 device;
    u16 subsystem_vendor;
    u16 subsystem_device;
    u8 revision;
    u32 class_code; // 0x030000 for a VGA-compatible display controller.
};

Status native_module_sysfs_device(
    const NativeModuleContext& context,
    ModuleCharRegion* region,
    const ModuleSysfsDevice& device
);

} // namespace ok
