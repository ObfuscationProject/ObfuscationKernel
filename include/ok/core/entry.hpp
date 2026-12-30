#pragma once

#include "ok/core/kernel.hpp"
#include "ok/fs/archive.hpp"

namespace ok
{

using KernelDebugWrite = void (*)(void* context, std::string_view text);

struct KernelDebugSink
{
    void* context{};
    KernelDebugWrite write{};

    void emit(std::string_view text) const
    {
        if (write != nullptr)
        {
            write(context, text);
        }
    }
};

enum class KernelBootMode : u8
{
    normal,
    debug,
};

struct KernelEntryConfig
{
    KernelBootMode mode{KernelBootMode::normal};
    KernelConfig kernel{};
    KernelDebugSink debug{};
    // Secondary-CPU bring-up, run once after the kernel booted and before the
    // debug report; null where nothing starts secondaries (hosted models).
    Status (*start_secondary_cpus)(Kernel& kernel){};
};

struct KernelEntryResult
{
    Status status{};
    KernelTestReport tests{};
    usize debug_test_points{};
    u64 display_checksum{};
};

Status ok_kernel_entry(const KernelEntryConfig& config, KernelEntryResult* result = nullptr);
Result<std::string_view> ok_debug_shell_execute(std::string_view command);
Status ok_debug_shell_show_gui();
Status ok_debug_shell_close_gui();
Status ok_debug_shell_set_gui_input(std::string_view line);
Status ok_debug_shell_scroll_gui(i32 rows);
Status ok_debug_shell_open_file_manager_shortcut();
Status ok_debug_shell_tick();
bool ok_debug_shell_has_foreground_process();
Status ok_debug_shell_interrupt();
Status ok_gui_mouse_event(i32 delta_x, i32 delta_y, bool left_button);
Status ok_gui_mouse_position_event(i32 x, i32 y, bool left_button);
Status ok_gui_key_event(int key);
Status ok_gui_close_debug_surfaces();
Status ok_start_boot_extension();
Status ok_start_userland(fs::BootArchive archive);
Status ok_start_userland(fs::BootArchive archive, sched::IdentityRetirement retirement);
class NativeShutdownBoundary;
Result<SystemPowerAction> ok_advance_native_shutdown(const NativeShutdownBoundary&);
bool ok_step_userland();
Status ok_poll_network();
void ok_flush_oom_log();
[[nodiscard]] u64 ok_network_deadline();
Status ok_userland_status();
bool ok_userland_idle();
[[nodiscard]] u64 ok_userland_deadline();
void ok_userland_input(char value, sched::WakeSource source);
SystemPowerAction ok_system_power_action();
bool ok_debug_shell_gui_ready();
bool ok_debug_shell_gui_open();

inline constexpr int ok_input_open_shell = 0x1001;
inline constexpr int ok_input_open_file_manager = 0x1002;

extern "C" int ok_kernel_main(const KernelEntryConfig* config);

} // namespace ok
