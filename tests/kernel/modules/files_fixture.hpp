#pragma once

// Shared by the in-guest module files check
// (tests/kernel/points/module_files_checks.hpp) and the fixture module
// files.cpp, which exercises the module file exports (GPU plan K2 rows 12,
// 13, 14, 15 and 16), and by the native runtime's driver-backed mapping
// check (src/user/runtime/module_files.cpp). Not part of the SDK contract.

#include "ok/core/module_services.hpp"

#include <string_view>

namespace ok::test::files_fixture
{

inline constexpr std::string_view module_name{"ok-fixture-files"};
inline constexpr std::string_view interface_name{"ok.test.module-files.v1"};
inline constexpr std::string_view device_name{"module-files-0"};

// ioctl requests of the fixture's device file.
inline constexpr u32 echo = 0xc0084d01;       // Copies {in, out} in and out of the caller.
inline constexpr u32 make_anon = 0x4d02;      // Creates and installs an anonymous file; returns its descriptor.
inline constexpr u32 get_anon = 0x4d03;       // fget of the argument's descriptor; 1 when it is the fixture's.
inline constexpr u32 double_value = 0x4d05;   // Returns argument * 2 (no copy).
inline constexpr u32 anon_value = 0x4d10;     // On an anonymous file: the low byte of its token.
// On an anonymous file: wait for the fixture's completion, the argument the
// timeout in milliseconds; 0, module_restart_syscall (interrupted) or -110.
inline constexpr u32 wait_done = 0x4d11;               // Interruptible.
inline constexpr u32 wait_done_uninterruptible = 0x4d12;
inline constexpr u32 anon_token = 0x5eed1234;
inline constexpr u32 render_minor = 128;
// Row 15: the fake mmap offset of the fixture's two-page buffer object.
inline constexpr u64 buffer_offset = 0x10000000;
inline constexpr u32 buffer_pages = 2;

struct FilesReport
{
    u32 refusals{0};
    u32 dynamic_major{0};
};

struct MapCounts
{
    u32 mmaps{0};
    u32 faults{0};
    u32 opens{0};
    u32 closes{0};
    u32 refused{0};
};

struct FilesCounts
{
    u32 opens{0};
    u32 releases{0};
    u32 anon_releases{0};
    u32 polls{0};
};

class FilesFixtureDevice
{
  public:
    // Registers 226 with dri/card0 and dri/renderD128 and a platform sysfs
    // description, and checks the refusals.
    virtual Status exercise(FilesReport &report) = 0;
    [[nodiscard]] virtual FilesCounts counts() const = 0;
    // An anonymous file holding the module's reference (dropped by drop_anon).
    virtual Result<ModuleFile *> make_anon() = 0;
    virtual Status drop_anon(ModuleFile *file) = 0;
    // Makes the device file readable and wakes it.
    virtual void fill(ModuleFile *file) = 0;
    // Unregisters the region.
    virtual Status teardown() = 0;
    // Row 15: an anonymous file holding the module's reference whose mmap
    // shows a two-page buffer object (buffer_offset; page n filled with
    // pattern + n), dropped by drop_anon.
    virtual Result<ModuleFile *> make_buffer(u8 pattern) = 0;
    // The module's view of one buffer byte.
    [[nodiscard]] virtual u8 buffer_byte(u32 page, u32 offset) const = 0;
    // "Moves" the buffer: zaps every mapping of it, then refills it.
    virtual Status move_buffer(u8 pattern) = 0;
    [[nodiscard]] virtual MapCounts map_counts() const = 0;
    // Frees the buffer's pages (after its last map_close).
    virtual Status drop_buffer() = 0;
    // Signals (module-files.md): a kernel task of the module completes the
    // fixture's completion after `delay_ms`; the waits that ended
    // interrupted; stops the task.
    virtual Status arm_done(u64 delay_ms) = 0;
    [[nodiscard]] virtual u32 interrupted_waits() const = 0;
    virtual Status stop_done() = 0;

  protected:
    ~FilesFixtureDevice() = default;
};

} // namespace ok::test::files_fixture
