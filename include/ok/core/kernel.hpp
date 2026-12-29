#pragma once

#include "ok/apps/file_manager.hpp"
#include "ok/apps/shell.hpp"
#include "ok/apps/task_manager.hpp"
#include "ok/arch/arch.hpp"
#include "ok/core/extension.hpp"
#include "ok/core/power.hpp"
#include "ok/driver/driver.hpp"
#include "ok/fs/simplefs.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/gui/module.hpp"
#include "ok/interrupt/interrupt.hpp"
#include "ok/ipc/ipc.hpp"
#include "ok/memory/memory.hpp"
#include "ok/memory/physical_map.hpp"
#include "ok/net/native_tcp_ethernet.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/net.hpp"
#include "ok/net/tcp_stream_checked.hpp"
#include "ok/net/transmit_backlog.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/smp.hpp"
#include "ok/syscall/syscall.hpp"
#include "ok/user/user.hpp"

#include <array>

namespace ok
{

struct KernelModuleModes
{
    memory::TranslationMode memory{memory::TranslationMode::linear};
    interrupt::DispatchMode interrupts{interrupt::DispatchMode::direct};
    smp::TopologyMode smp{smp::TopologyMode::single_core};
    sched::SchedulingMode scheduler{sched::SchedulingMode::round_robin};
    ipc::DeliveryMode ipc{ipc::DeliveryMode::copy};
    syscall::DispatchMode syscalls{syscall::DispatchMode::trap};
    driver::IoMode drivers{driver::IoMode::polling};
    fs::FileSystemMode filesystem{fs::FileSystemMode::ram_only};
    user::TransitionMode user{user::TransitionMode::simulated};
};

struct KernelConfig
{
    arch::Architecture architecture{arch::configured_architecture()};
    // Normalized discovered boot memory in physical addresses; the caller owns
    // it. Freestanding boots require a product-grade map. Null selects the
    // synthetic map that only hosted model builds provide.
    const memory::PhysicalMemoryMap* physical_memory{nullptr};
    uptr direct_map_offset{0}; // Frame address = physical + offset (MIPS KSEG0).
    usize timer_hz{1000};
    KernelModuleModes modes{};
    KernelExtension* extension{nullptr}; // Optional statically linked distribution extension; caller owns lifetime.
};

struct KernelTestReport
{
    bool memory{false};
    bool interrupts{false};
    bool ipc{false};
    bool vfs{false};
    bool simplefs{false};
    bool ext4{false};
    bool syscalls{false};
    bool user_mode{false};
    bool display{false};
    bool gpu{false};
    bool gui{false};
    bool input{false};
    bool posix{false};
    bool bus{false};
    bool usb{false};
    bool net{false};
    bool shell{false};
    bool modes{false};
    bool modules{false};
    bool vm{false};
    bool proc{false};
    bool elf{false};
    bool userland{false};
    bool vfs_unix{false};
    bool devfs{false};
    bool pipe{false};
    bool tty{false};
    bool linux_abi{false};
    bool linux_syscalls{false};
    bool driver_abi{false};
    bool module_load{false};
    bool netdev{false};
    bool sockets{false};
    bool block{false};
    bool ext4_readonly{false};
    bool smp_roadmap{false};
    bool irq_roadmap{false};
    bool preempt{false};
    usize module_count{0};
    usize module_failed_count{0};
};

class Kernel final
{
public:
    Kernel();
    ~Kernel();

    Status boot(KernelConfig config);
    Status run_debug_test_suite();
    Status handle_gui_mouse(i32 delta_x, i32 delta_y, bool left_button);
    Status handle_gui_mouse_position(i32 x, i32 y, bool left_button);
    Status handle_gui_scroll(i32 rows);
    Status handle_gui_key(int key);
    Status tick();
    // Secondary bring-up records the CPUs it discovered and those that came
    // online; the scheduler then places work on the online ones only.
    Status publish_cpu_topology(usize discovered, u32 online_mask);
    Status poll_network();
    [[nodiscard]] u64 network_deadline();
    // A datagram send's frame (spec 4.13): offered to the NIC at once under
    // the net_stack lock; when the NIC would block it is queued for the
    // network poller, and a full queue refuses it (no_space, ENOBUFS).
    Status transmit_datagram(std::span<const std::byte> frame);

    struct TransmitStats
    {
        u64 direct{}, queued{}, flushed{}, refused{}, dropped{};
        usize pending{};
    };

    [[nodiscard]] TransmitStats transmit_backlog() const
    {
        const decltype(net_stack_)::Guard stack(net_stack_);
        const auto& tx = transmit_backlog_;
        return {tx.direct(), tx.queued(), tx.flushed(), tx.refused(), tx.dropped(), tx.size()};
    }

    struct NetworkStatistics
    {
        net::TcpWaitStats tcp{};
        u64 direct{}, queued{}, flushed{}, refused{}, dropped{};
        usize pending{};
    };

    [[nodiscard]] NetworkStatistics network_statistics();

    Status activate_native_tcp();
    // Configures the link once: the distribution's interface configuration
    // when it has one, else its static link.
    Status activate_network();

    // Extension callbacks may revoke the socket caller before configuration.
    template <class Live>
    requires requires(Live& live) {
        { live() } -> std::same_as<bool>;
    }
    Status activate_network(Live live)
    {
        if (native_udp_.configured())
        {
            return Status::success();
        }
        auto* active = extension();
        if (!active)
        {
            return Status::unsupported("network extension is absent");
        }
        auto config = active->network_interface(*this);
        if (!live())
        {
            return Status::denied("network activation lost its caller");
        }
        Status configured{};
        if (config)
        {
            configured = native_udp_.configure(config.value());
        }
        else if (config.status().code() != StatusCode::unsupported)
        {
            return config.status();
        }
        else
        {
            auto link = active->network_link(*this);
            if (!live())
            {
                return Status::denied("network activation lost its caller");
            }
            if (!link)
            {
                return link.status();
            }
            configured = native_udp_.configure(link.value());
        }
        if (!configured)
        {
            return configured;
        }
        if (auto status = native_tcp_.endpoints()
                              .set_interface_mtu(network_interface_.config().mtu, network_interface_.ipv6_mtu());
            !status)
        {
            return status;
        }
        // Neighbour, address and protocol timers run on the network clock from
        // the first pass on, whichever socket family brought the link up.
        auto now = native_tcp_now();
        if (!now)
        {
            return now.status();
        }
        usize available;
        {
            const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
            available = transmit_backlog_.available();
        }
        return publish_udp_admission(available);
    }

    Result<u64> native_tcp_now();
    Result<u32> native_tcp_iss(net::tcp::Endpoint local, net::tcp::Endpoint peer);
    Result<sched::ProcessId> create_ui_process(
        std::string_view name,
        uptr entry,
        uptr stack_top,
        user::Credentials credentials
    );
    Status open_file_manager(std::string_view path, bool foreground_shell_child = false);
    Status close_file_manager();
    Status open_task_manager(bool foreground_shell_child = false, std::string_view program_name = "task-manager");
    Status close_task_manager();
    Status close_debug_gui();
    Status kill_process(sched::ProcessId pid);
    Status supervise_daemons();
    Status load_external_kernel_module(std::string_view path);
    Status request_power_action(SystemPowerAction action);
    Status shutdown_preflight_producers(bool revalidating = false);
    Status shutdown_close_admission();
    Status shutdown_stop_producers();
    [[nodiscard]] Status shutdown_verify_producers_stopped() const;
    // The failure of an output that did not stop, reported after the seal.
    [[nodiscard]] Status shutdown_playback_status() const;

    [[nodiscard]] bool booted() const
    {
        return booted_;
    }

    [[nodiscard]] usize debug_test_points_run() const
    {
        return debug_test_points_run_;
    }

    [[nodiscard]] const KernelTestReport& test_report() const
    {
        return test_report_;
    }

    [[nodiscard]] arch::ArchOperations& arch()
    {
        return *arch_;
    }

    [[nodiscard]] interrupt::InterruptDispatcher& interrupts()
    {
        return interrupts_;
    }

    [[nodiscard]] memory::MemoryManager& memory()
    {
        return memory_;
    }

    [[nodiscard]] sched::Scheduler& scheduler()
    {
        return scheduler_;
    }

    [[nodiscard]] smp::CpuTopology& topology()
    {
        return topology_;
    }

    [[nodiscard]] ipc::IpcRouter& ipc()
    {
        return ipc_;
    }

    [[nodiscard]] syscall::Table& syscalls()
    {
        return syscalls_;
    }

    [[nodiscard]] driver::DriverManager& drivers()
    {
        return drivers_;
    }

    std::string_view record_oom(const memory::Victim& victim);
    void flush_oom_log();

    [[nodiscard]] driver::ConsoleDriver& console()
    {
        return console_driver_;
    }

    [[nodiscard]] driver::FramebufferDisplayDriver& display()
    {
        return display_driver_;
    }

    [[nodiscard]] driver::VirtioGpuPciDisplayDriver& virtio_gpu()
    {
        return virtio_gpu_driver_;
    }

    [[nodiscard]] gui::GuiModule& gui()
    {
        return gui_module_;
    }

    [[nodiscard]] KernelExtension* extension()
    {
        return config_.extension;
    }

    Status start_extension();

    [[nodiscard]] apps::KernelFileManager& file_manager()
    {
        if (active_file_manager_index_ < file_managers_.size())
        {
            return file_managers_[active_file_manager_index_];
        }
        return inactive_file_manager_;
    }

    [[nodiscard]] apps::KernelTaskManager& task_manager()
    {
        if (active_task_manager_index_ < task_managers_.size())
        {
            return task_managers_[active_task_manager_index_];
        }
        return inactive_task_manager_;
    }

    [[nodiscard]] ModuleManager& kernel_modules()
    {
        return kernel_modules_;
    }

    [[nodiscard]] driver::VirtioBlockDriver& virtio_block()
    {
        return virtio_block_driver_;
    }

    [[nodiscard]] driver::KeyboardDriver& keyboard()
    {
        return keyboard_driver_;
    }

    [[nodiscard]] driver::Ps2MouseDriver& mouse()
    {
        return mouse_driver_;
    }

    [[nodiscard]] driver::PciBusDriver& pci()
    {
        return pci_bus_driver_;
    }

    [[nodiscard]] driver::UsbXhciControllerDriver& usb()
    {
        return usb_xhci_driver_;
    }

    [[nodiscard]] driver::UsbHidKeyboardDriver& usb_keyboard()
    {
        return usb_keyboard_driver_;
    }

    [[nodiscard]] driver::UsbHidMouseDriver& usb_mouse()
    {
        return usb_mouse_driver_;
    }

    [[nodiscard]] driver::BlockDevice& disk()
    {
        return virtio_block_driver_.bound() ? static_cast<driver::BlockDevice&>(virtio_block_driver_)
                                            : static_cast<driver::BlockDevice&>(ram_block_driver_);
    }

    [[nodiscard]] std::string_view disk_name() const
    {
        return virtio_block_driver_.bound() ? virtio_block_driver_.name() : ram_block_driver_.name();
    }

    [[nodiscard]] fs::VirtualFileSystem& vfs()
    {
        return vfs_;
    }

    [[nodiscard]] fs::SimpleDiskFileSystem& simplefs()
    {
        return simplefs_;
    }

    [[nodiscard]] net::NetworkStack& network()
    {
        return network_;
    }

    [[nodiscard]] net::NativeUdpService& native_udp()
    {
        return native_udp_;
    }

    [[nodiscard]] net::EthernetInterface& network_interface()
    {
        return network_interface_;
    }

    [[nodiscard]] const net::NativeUdpExecutor& native_udp_executor() const
    {
        return native_udp_executor_;
    }

    [[nodiscard]] net::NativeTcpStreamService& native_tcp()
    {
        return native_tcp_;
    }

    [[nodiscard]] net::TcpStreamOperations& native_tcp_operations()
    {
        return native_tcp_operations_;
    }

    [[nodiscard]] net::TcpStreamWaits& native_tcp_waits()
    {
        return native_tcp_waits_;
    }

    [[nodiscard]] const net::NativeTcpEthernetExecutor& native_ethernet_executor() const
    {
        return native_ethernet_executor_;
    }

    [[nodiscard]] posix::PosixService& posix()
    {
        return posix_;
    }

    [[nodiscard]] user::UserSpaceManager& user_space()
    {
        return user_space_;
    }

    [[nodiscard]] KernelDebugShell& debug_shell()
    {
        return debug_shell_;
    }

    [[nodiscard]] SystemPowerAction power_action() const
    {
        return power_action_;
    }

private:
    friend Status commit_native_shutdown(Kernel&, ShutdownTicket);
    Status shutdown_drain_transmit(usize& abandoned);
    Status retire_native_link(Status cause);
    Status refresh_extension(bool focus);
    Status extension_surface_action(gui::SurfaceId surface, ExtensionSurfaceAction action);
    Status register_builtin_interrupts(driver::TimerDriver& timer);
    Status register_builtin_syscalls(posix::PosixService& posix);
    Status ensure_kernel_log_file();
    Status append_kernel_log_line(std::string_view line);
    Status log_boot_line(std::string_view line);
    Status log_daemon_restart(
        std::string_view kind,
        std::string_view process_name,
        sched::ProcessId previous_pid,
        sched::ProcessId pid
    );
    Status run_ext4_test();
    Status handle_gui_window_event(gui::WindowEvent event);
    Status handle_gui_close_request(gui::SurfaceId surface);
    Status handle_gui_surface_changed(gui::SurfaceId surface);
    Status handle_gui_taskbar_launcher(gui::TaskbarApp app);
    Status sync_gui_credentials_from_surface(gui::SurfaceId surface);
    Status reconcile_file_managers();
    Status reconcile_task_managers();
    Status close_file_manager_at(usize index, bool kill_process, bool notify_shell);
    Status close_task_manager_at(usize index, bool kill_process, bool notify_shell);
    Status close_all_file_managers();
    Status close_all_task_managers();
    Status focus_file_manager();
    Status focus_file_manager_at(usize index);
    Status focus_task_manager();
    Status focus_task_manager_at(usize index);
    Result<fs::FileBuffer> read_external_module_file(std::string_view path);
    Status force_close_gui_surface(gui::SurfaceId surface);
    Status note_ignored_gui_close(gui::SurfaceId surface);
    Status show_force_close_prompt(gui::SurfaceId surface);
    void clear_gui_close_attempt(gui::SurfaceId surface);
    [[nodiscard]] Result<usize> find_file_manager_by_surface(gui::SurfaceId surface) const;
    [[nodiscard]] Result<usize> find_file_manager_by_process(sched::ProcessId pid) const;
    [[nodiscard]] Result<usize> find_task_manager_by_surface(gui::SurfaceId surface) const;
    [[nodiscard]] Result<usize> find_task_manager_by_process(sched::ProcessId pid) const;

    struct GuiCloseAttempt
    {
        gui::SurfaceId surface{0};
        gui::SurfaceId prompt_surface{0};
        u8 count{0};
    };

    bool booted_{false};
    bool gui_mouse_left_down_{false};
    SystemPowerAction power_action_{SystemPowerAction::none};
    usize debug_test_points_run_{0};
    u64 kernel_tick_count_{0};
    u64 native_tcp_clock_generation_{};
    u64 native_tcp_last_nanoseconds_{};
    bool network_poll_active_{};
    bool network_sampled_{};
    bool network_probe_queried_{};
    bool shutdown_admission_closed_{};
    bool shutdown_stop_started_{};
    bool shutdown_producers_stopped_{};
    Status shutdown_playback_{};
    u64 task_manager_next_refresh_tick_{0};
    KernelTestReport test_report_{};
    KernelConfig config_{};
    arch::ArchOperations* arch_{nullptr};
    // Only CPU 0 stages and drains this line.
    FixedString<128> pending_oom_{};
    // Diagnostic disks and surfaces return their buffers before slab teardown.
    memory::MemoryManager memory_;
    driver::ConsoleDriver console_driver_{};
    driver::TimerDriver timer_driver_{};
    driver::NullBlockDriver null_block_driver_{};
    driver::RamBlockDriver ram_block_driver_{};
    driver::VirtioBlockDriver virtio_block_driver_{};
    driver::FramebufferDisplayDriver display_driver_{};
    driver::VirtioGpuPciDisplayDriver virtio_gpu_driver_{};
    gui::GuiModule gui_module_{};
    StaticVector<apps::KernelFileManager, gui::max_gui_surfaces> file_managers_{};
    apps::KernelFileManager inactive_file_manager_{};
    usize active_file_manager_index_{gui::max_gui_surfaces};
    StaticVector<apps::KernelTaskManager, gui::max_gui_surfaces> task_managers_{};
    apps::KernelTaskManager inactive_task_manager_{};
    usize active_task_manager_index_{gui::max_gui_surfaces};
    driver::KeyboardDriver keyboard_driver_{};
    driver::Ps2MouseDriver mouse_driver_{};
    driver::PciBusDriver pci_bus_driver_{};
    driver::UsbXhciControllerDriver usb_xhci_driver_{};
    driver::UsbHidKeyboardDriver usb_keyboard_driver_{};
    driver::UsbHidMouseDriver usb_mouse_driver_{};
    interrupt::InterruptDispatcher interrupts_;
    smp::CpuTopology topology_;
    ipc::IpcRouter ipc_;
    syscall::Table syscalls_;
    // Backing storage and UDP endpoints outlive scheduler resource drainage.
    fs::SimpleDiskFileSystem simplefs_;
    fs::VirtualFileSystem vfs_;
    net::NetworkStack network_;
    net::EthernetInterface network_interface_;
    net::NativeUdpService native_udp_;
    net::NativeUdpExecutor native_udp_executor_;
    net::NativeTcpStreamService native_tcp_;
    sched::Scheduler scheduler_;
    net::TcpStreamOperations native_tcp_operations_;
    net::TcpStreamWaits native_tcp_waits_;
    net::NativeTcpEthernetExecutor native_ethernet_executor_;
    // The network stack's lock (rank net_stack) and the datagram frames the
    // NIC could not take at once.
    mutable smp::RankedSpinLock<smp::LockRank::net_stack> net_stack_{};
    net::TransmitBacklog<> transmit_backlog_{};
    // Under net_stack: offers the backlog to the NIC; true when it is empty.
    bool flush_transmit_backlog_locked();
    Status publish_udp_admission(usize available, sched::WakeSource source = sched::WakeSource::thread);
    net::LinkProbe network_probe_;
    ModuleManager kernel_modules_;
    driver::DriverManager drivers_;
    posix::PosixService posix_;
    user::UserSpaceManager user_space_;
    KernelDebugShell debug_shell_;
    StaticVector<GuiCloseAttempt, gui::max_gui_surfaces> gui_close_attempts_{};
};

// kernel.cpp defines this for the sizes it was built with. A unit built with
// other macros asks for other sizes and does not link, instead of reading the
// kernel's objects at wrong offsets.
template <usize KernelSize, usize Memory, usize Files, usize Scheduler, usize Posix, usize Network>
struct KernelLayout
{
    static void agreed() noexcept;
};

using CurrentKernelLayout = KernelLayout<
    sizeof(Kernel),
    sizeof(memory::MemoryManager),
    sizeof(fs::VirtualFileSystem),
    sizeof(sched::Scheduler),
    sizeof(posix::PosixService),
    sizeof(net::EthernetInterface)>;

#ifdef OK_KERNEL_FREESTANDING
[[gnu::used]] inline constexpr auto kernel_layout_agreed = &CurrentKernelLayout::agreed;
#endif

} // namespace ok
