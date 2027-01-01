#include "ok/core/kernel.hpp"

#if defined(OK_LIBLINUX_NET)
#include "../domain/boot.hpp"
#endif
#include "../arch/shutdown_input.hpp"
#include "../interrupt/shutdown.hpp"
#include "../user/native_lifecycle.hpp"
#include "network_accounting.hpp"
#include "ok/abi/linux_native.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/smp.hpp"
#include "ok/arch/terminal_power.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/entry.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/native_shutdown.hpp"
#include "ok/display/device.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/native_udp_sdk_profile.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/process.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/user/linux_route_dump.hpp"
#include "ok/user/native_futex_wake_operation_sdk_profile.hpp"
#include "ok/user/runtime.hpp"

// Weak like the runtime's: hosted builds of this unit have no console.
extern "C" void ok_platform_console_write_char(char) __attribute__((weak));

namespace ok
{
namespace
{
// Who carries Ethernet frames: the driver domain once it has attached, else the distribution.
KernelExtension* network_device(Kernel& kernel)
{
#if defined(OK_LIBLINUX_NET)
    return domain::network_device(kernel);
#else
    return kernel.extension();
#endif
}

#ifndef OK_KERNEL_FREESTANDING
// Hosted model builds only: bookkeeping over addresses that are never touched.
constexpr memory::MemoryRegion synthetic_memory{
    .base = 0x0010'0000,
    .size = 64 * 1024 * 1024,
    .type = memory::RegionType::usable
};
memory::FrameMetadataStorage<synthetic_memory.size / 4096> synthetic_frame_metadata;
#endif

Status initialize_memory(memory::MemoryManager& memory, const KernelConfig& config, usize page_size)
{
    if (config.physical_memory != nullptr)
    {
        if (!config.physical_memory->product_grade())
        {
            return Status::invalid_argument("boot memory map is synthetic or not normalized");
        }
        if (auto status = memory.initialize(*config.physical_memory, page_size, config.direct_map_offset); !status.ok())
        {
            return status;
        }
        return memory.initialize_objects();
    }
#ifdef OK_KERNEL_FREESTANDING
    return Status::not_found("boot memory map is absent");
#else
    return memory.initialize({&synthetic_memory, 1}, page_size, synthetic_frame_metadata.bytes);
#endif
}

driver::DisplayBackend display_backend_for_arch(arch::Architecture architecture)
{
    switch (architecture)
    {
        case arch::Architecture::i386:
        case arch::Architecture::x86_64:
            return driver::DisplayBackend::virtio_gpu_pci;
        case arch::Architecture::aarch64:
        case arch::Architecture::rv64:
            return driver::DisplayBackend::ramfb;
        case arch::Architecture::arm32:
        case arch::Architecture::rv32:
        case arch::Architecture::loongarch64:
        case arch::Architecture::mips:
        case arch::Architecture::mips64:
        case arch::Architecture::ppc:
            return driver::DisplayBackend::memory_framebuffer;
    }
    return driver::DisplayBackend::memory_framebuffer;
}

std::string_view user_label_for(const user::UserSpaceManager& users, user::Credentials credentials)
{
    if (credentials.kernel_space)
    {
        return "kernel";
    }
    if (const auto* account = users.users().find_by_uid(credentials.euid); account != nullptr)
    {
        return account->name.view();
    }
    return "user";
}

std::span<const std::byte> bytes_for(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

bool cpu_accepts_work(smp::CpuState state)
{
    return state == smp::CpuState::boot || state == smp::CpuState::online;
}

constexpr u64 task_manager_refresh_interval_ticks = 8;

template <usize Capacity>
Status append_unsigned(FixedString<Capacity>& out, u64 value)
{
    constexpr u64 powers[] = {
        10'000'000'000'000'000'000ull,
        1'000'000'000'000'000'000ull,
        100'000'000'000'000'000ull,
        10'000'000'000'000'000ull,
        1'000'000'000'000'000ull,
        100'000'000'000'000ull,
        10'000'000'000'000ull,
        1'000'000'000'000ull,
        100'000'000'000ull,
        10'000'000'000ull,
        1'000'000'000ull,
        100'000'000ull,
        10'000'000ull,
        1'000'000ull,
        100'000ull,
        10'000ull,
        1'000ull,
        100ull,
        10ull,
        1ull,
    };
    bool started = false;
    for (const auto power : powers)
    {
        u8 digit = 0;
        while (value >= power)
        {
            value -= power;
            ++digit;
        }
        if (digit != 0 || started || power == 1)
        {
            if (auto status = out.append(static_cast<char>('0' + digit)); !status.ok())
            {
                return status;
            }
            started = true;
        }
    }
    return Status::success();
}

} // namespace

namespace
{
// Construction and all network operations are serialized on the boot CPU.
// Identity zero is terminal; a retired identity is never returned again.
net::tcp::TableIdentity allocate_tcp_identity()
{
    static u64 last{};
    return {last == ~u64{0} ? 0 : ++last};
}
} // namespace

Kernel::Kernel()
    : arch_(&arch::arch_operations(arch::configured_architecture()))
    , native_tcp_(allocate_tcp_identity())
    , native_tcp_operations_(scheduler_, native_tcp_)
    , native_tcp_waits_(scheduler_, native_tcp_)
{
    static_cast<void>(native_udp_.attach_interface(network_interface_));
    static_cast<void>(scheduler_.set_native_udp_service(native_udp_));
    static_cast<void>(scheduler_.set_native_tcp_service(native_tcp_));
    static_cast<void>(native_udp_executor_.use_shared_link());
}

Kernel::~Kernel()
{
    // Fallible shutdown uses the scheduler report explicitly. This fallback
    // retires resource edges while VFS nodes and UDP services still exist.
    static_cast<void>(scheduler_.drain_all_resources());
}

Status Kernel::boot(KernelConfig config)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (booted_)
    {
        return Status::already_exists("kernel instance is already booted");
    }
    if (native_udp_executor_.activated())
    {
        return Status::busy("native UDP executor cannot be reset after link activation");
    }
    if (native_udp_.configured() || !native_udp_.status())
    {
        return Status::busy("native UDP readiness owner cannot be reset after configuration or retirement");
    }
    if (native_udp_.active_sockets())
    {
        return Status::busy("native UDP endpoints must be retired before boot reset");
    }
    const auto protocol = native_tcp_.endpoints().pools();
    if (native_tcp_clock_generation_ || native_tcp_.active_streams() || native_tcp_waits_.records()
        || protocol.connections || protocol.listeners || protocol.prepared || protocol.retired)
    {
        return Status::busy("native TCP owners and protocol state prohibit boot reset");
    }
    if (auto status = scheduler_.set_native_udp_service(native_udp_); !status.ok())
    {
        return status;
    }
    if (auto status = scheduler_.set_native_tcp_service(native_tcp_); !status)
    {
        return status;
    }
    if (auto status = native_tcp_.endpoints().status(); !status)
    {
        return status;
    }
    if (auto status = native_tcp_waits_.status(); !status)
    {
        return status;
    }
    if (auto status = arch::validate_architecture(config.architecture); !status.ok())
    {
        return status;
    }
    test_report_ = {};
    kernel_modules_ = {};
    static_cast<void>(gui_module_.stop());
    file_managers_.clear();
    inactive_file_manager_.mark_closed();
    active_file_manager_index_ = gui::max_gui_surfaces;
    task_managers_.clear();
    inactive_task_manager_.mark_closed();
    active_task_manager_index_ = gui::max_gui_surfaces;
    gui_close_attempts_.clear();
    debug_test_points_run_ = 0;
    kernel_tick_count_ = 0;
    task_manager_next_refresh_tick_ = 0;
    gui_mouse_left_down_ = false;
    config_ = config;
    arch_ = &arch::arch_operations(config_.architecture);
    memory_.set_translation_mode(config_.modes.memory);
    interrupts_.set_mode(config_.modes.interrupts);
    topology_.set_mode(config_.modes.smp);
    scheduler_.set_mode(config_.modes.scheduler);
    ipc_.set_mode(config_.modes.ipc);
    syscalls_.set_mode(config_.modes.syscalls);
    vfs_.set_mode(config_.modes.filesystem);
    user_space_.set_mode(config_.modes.user);
    display_driver_.set_backend(display_backend_for_arch(config_.architecture));
    keyboard_driver_.set_mode(config_.modes.drivers);
    mouse_driver_.set_mode(config_.modes.drivers);

    // Only the boot CPU runs until secondary bring-up started others for real;
    // the profile's hardware thread count is metadata, not discovery.
    if (auto status = topology_.initialize(1); !status.ok())
    {
        return status;
    }
    if (auto status = topology_.mark_online(0); !status.ok())
    {
        return status;
    }
    if (auto status = scheduler_.configure_cpus(topology_.cpu_count()); !status.ok())
    {
        return status;
    }

    if (auto status = initialize_memory(memory_, config_, arch_->page_size()); !status.ok())
    {
        return status;
    }
    if (memory_.objects().initialized())
    {
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
        if (auto status = user::native::bind_process_columns(*this); !status)
        {
            return status;
        }
#endif
        if (auto status = scheduler_.bind_process_frames(memory_.frames(), memory_.frames().free_frames()); !status)
        {
            return status;
        }
        if (auto status = gui_module_.compositor().bind_storage(memory_.objects()); !status)
        {
            return status;
        }
        if (auto status = ram_block_driver_.bind_storage(memory_.objects()); !status)
        {
            return status;
        }
        if (auto status = virtio_block_driver_.bind_storage(memory_.objects()); !status)
        {
            return status;
        }
        if (auto status = native_tcp_.endpoints().attach_storage(memory_.objects()); !status)
        {
            return status;
        }
    }
    native_module_loader().bind(memory_.frames(), &vfs_, &memory_.objects(), config_.direct_map_offset);
    bind_module_files(posix_, scheduler_);

    if (auto status = drivers_.add(console_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(timer_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(null_block_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(ram_block_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(virtio_block_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(display_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(virtio_gpu_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(keyboard_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(mouse_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(pci_bus_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(usb_xhci_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(usb_keyboard_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = drivers_.add(usb_mouse_driver_); !status.ok())
    {
        return status;
    }

    if (auto status = drivers_.start_all(); !status.ok())
    {
        return status;
    }
    if (const auto* block = pci_bus_driver_.find_class(0x01, 0x00, 0x00); block != nullptr)
    {
        if (auto status = virtio_block_driver_.bind(*block); !status.ok())
        {
            return status;
        }
    }
    if (const auto* gpu = pci_bus_driver_.find_class(0x03, 0x00, 0x00); gpu != nullptr)
    {
        if (auto status = virtio_gpu_driver_.bind(*gpu); !status.ok())
        {
            return status;
        }
        display_driver_.set_backend(driver::DisplayBackend::virtio_gpu_pci);
    }

    const auto idle_context = arch_->make_kernel_context(0x1000, 0x8000);
    auto idle = scheduler_.create_process("idle", idle_context);
    if (!idle)
    {
        return idle.status();
    }
    if (auto status = scheduler_.set_runnable(idle.value()); !status.ok())
    {
        return status;
    }
    for (usize cpu = 1; cpu < topology_.cpu_count(); ++cpu)
    {
        const auto cpu_context = arch_->make_kernel_context(
            0x1000 + static_cast<uptr>(cpu) * 0x100,
            0x8000 + static_cast<uptr>(cpu) * 0x1000
        );
        if (auto thread = scheduler_.create_thread(idle.value(), cpu_context); !thread)
        {
            return thread.status();
        }
    }
    if (!scheduler_.schedule_next())
    {
        return Status::fault("failed to schedule idle process");
    }
    if (auto status = topology_.record_schedule(0); !status.ok())
    {
        return status;
    }
    if (auto status = ensure_kernel_log_file(); !status.ok())
    {
        return status;
    }

    if (auto status = drivers_.bind_kernel_processes(scheduler_, *arch_, 0x10000, 0x20000); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[ daemon ] driver: guard armed for built-in driver processes"); !status.ok())
    {
        return status;
    }

    if (auto status = kernel_modules_.bind_kernel_process(scheduler_, *arch_, 0x2000, 0x9000); !status.ok())
    {
        return status;
    }
    gui_module_.bind_display(display_driver_);
    if (auto status = kernel_modules_.register_module(gui_module_); !status.ok())
    {
        return status;
    }
    if (auto status = kernel_modules_.start_all(); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[ daemon ] module: guard armed for kernel module processes"); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000000] obfuscationos: C++23 kernel services online"); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000001] arch: operations selected"); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000002] smp: boot cpu online, secondary cpu records ready"); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000003] memory: frame allocator and address space ready"); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000004] driver: console timer block framebuffer pcie usb input started");
        !status.ok())
    {
        return status;
    }
    // A missing splash surface must not prevent text boot.
    if (auto status = gui_module_.compositor().play_startup_animation();
        !status && status.code() != StatusCode::no_memory)
    {
        return status;
    }
    if (virtio_gpu_driver_.bound())
    {
        if (auto status = virtio_gpu_driver_.present(display_driver_); !status.ok())
        {
            return status;
        }
    }
    if (auto status = register_builtin_interrupts(timer_driver_); !status.ok())
    {
        return status;
    }
    if (auto status = posix_.initialize(vfs_, console_driver_, scheduler_); !status.ok())
    {
        return status;
    }
    if (auto status = network_.initialize(net::Ipv4Address{{127, 0, 0, 1}}); !status.ok())
    {
        return status;
    }
    if (auto status = debug_shell_.attach(*this); !status.ok())
    {
        return status;
    }
    if (auto status = register_builtin_syscalls(posix_); !status.ok())
    {
        return status;
    }

    if (auto status = ensure_kernel_log_file(); !status.ok())
    {
        return status;
    }
    if (auto status = log_boot_line("[    0.000005] fs: ram vfs mounted at /"); !status.ok())
    {
        return status;
    }
    auto simplefs_status = simplefs_.mount(disk());
    if (!simplefs_status.ok())
    {
        if (auto status = simplefs_.format(disk(), "okroot"); !status.ok())
        {
            return status;
        }
        if (auto status = log_boot_line("[    0.000006] fs: simplefs formatted on block device"); !status.ok())
        {
            return status;
        }
    }
    else if (auto status = log_boot_line("[    0.000006] fs: simplefs mounted from boot block device"); !status.ok())
    {
        return status;
    }
    booted_ = true;
    return Status::success();
}

Status Kernel::handle_gui_mouse(i32 delta_x, i32 delta_y, bool left_button)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    auto& compositor = gui_module_.compositor();
    if (compositor.state() != gui::GuiState::running)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }

    const bool click = left_button && !gui_mouse_left_down_;
    if (auto status = compositor.handle_mouse_delta(delta_x, delta_y, left_button); !status.ok())
    {
        gui_mouse_left_down_ = left_button;
        return status;
    }
    const auto window_event = compositor.consume_window_event();
    if (window_event.kind != gui::WindowEventKind::none)
    {
        if (auto status = handle_gui_window_event(window_event); !status.ok())
        {
            gui_mouse_left_down_ = left_button;
            return status;
        }
    }
    if (auto status = debug_shell_.reconcile_gui_windows(); !status.ok())
    {
        gui_mouse_left_down_ = left_button;
        return status;
    }
    if (auto status = reconcile_file_managers(); !status.ok())
    {
        gui_mouse_left_down_ = left_button;
        return status;
    }
    if (auto status = reconcile_task_managers(); !status.ok())
    {
        gui_mouse_left_down_ = left_button;
        return status;
    }
    if (click && window_event.kind == gui::WindowEventKind::none)
    {
        if (config_.extension != nullptr)
        {
            auto handled = config_.extension->pointer_click(*this, compositor.pointer_x(), compositor.pointer_y());
            if (!handled || handled.value())
            {
                gui_mouse_left_down_ = left_button;
                return handled ? Status::success() : handled.status();
            }
        }
        auto launcher = compositor.taskbar_launcher_at(compositor.pointer_x(), compositor.pointer_y());
        if (!launcher)
        {
            if (launcher.status().code() != StatusCode::not_found)
            {
                gui_mouse_left_down_ = left_button;
                return launcher.status();
            }
        }
        if (launcher && launcher.value() != gui::TaskbarApp::none)
        {
            if (auto status = handle_gui_taskbar_launcher(launcher.value()); !status.ok())
            {
                gui_mouse_left_down_ = left_button;
                return status;
            }
            gui_mouse_left_down_ = left_button;
            return Status::success();
        }
        const auto active = compositor.active_surface();
        if (auto manager = find_file_manager_by_surface(active))
        {
            active_file_manager_index_ = manager.value();
            if (auto status = file_managers_[manager.value()]
                                  .handle_mouse(compositor, vfs_, compositor.pointer_x(), compositor.pointer_y(), true);
                !status.ok())
            {
                gui_mouse_left_down_ = left_button;
                return status;
            }
        }
    }
    gui_mouse_left_down_ = left_button;
    return Status::success();
}

Status Kernel::handle_gui_mouse_position(i32 x, i32 y, bool left_button)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    auto& compositor = gui_module_.compositor();
    if (compositor.state() != gui::GuiState::running)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    if (auto status = compositor.set_pointer_position(x, y); !status.ok())
    {
        return status;
    }
    return handle_gui_mouse(0, 0, left_button);
}

Status Kernel::handle_gui_scroll(i32 rows)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    auto& compositor = gui_module_.compositor();
    if (compositor.state() != gui::GuiState::running)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }
    const auto active = compositor.active_surface();
    if (auto monitor = find_task_manager_by_surface(active))
    {
        active_task_manager_index_ = monitor.value();
        return task_managers_[monitor.value()].scroll_processes(compositor, *this, rows);
    }
    if (active != 0 && debug_shell_.owns_surface(active))
    {
        return debug_shell_.scroll_gui_history(rows);
    }
    return debug_shell_.scroll_gui_history(rows);
}

Status Kernel::handle_gui_key(int key)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    auto& compositor = gui_module_.compositor();
    if (compositor.state() != gui::GuiState::running)
    {
        return Status::not_initialized("GUI compositor is not running");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }

    const auto active = compositor.active_surface();
    if (config_.extension != nullptr)
    {
        auto handled = config_.extension->key(*this, key);
        if (!handled || handled.value())
        {
            return handled ? Status::success() : handled.status();
        }
    }
    if (key == ok_input_open_shell)
    {
        if (auto status = sync_gui_credentials_from_surface(active); !status.ok())
        {
            return status;
        }
        return debug_shell_.show_gui();
    }
    if (key == ok_input_open_file_manager)
    {
        if (auto status = sync_gui_credentials_from_surface(active); !status.ok())
        {
            return status;
        }
        return open_file_manager(posix_.getcwd(), false);
    }
    if (key == 0x03 && debug_shell_.foreground_process_id() != 0)
    {
        return debug_shell_.interrupt_foreground_process();
    }

    if (active != 0 && debug_shell_.owns_surface(active))
    {
        return debug_shell_.handle_key(active, key);
    }
    if (auto monitor = find_task_manager_by_surface(active))
    {
        active_task_manager_index_ = monitor.value();
        if (key == 0x03 && task_managers_[monitor.value()].process_id() != 0
            && debug_shell_.foreground_process_id() == task_managers_[monitor.value()].process_id())
        {
            return debug_shell_.interrupt_foreground_process();
        }
        return task_managers_[monitor.value()].handle_key(compositor, *this, key);
    }
    if (active != 0)
    {
        if (auto manager = find_file_manager_by_surface(active))
        {
            active_file_manager_index_ = manager.value();
            return file_managers_[manager.value()].handle_key(compositor, vfs_, key);
        }
    }
    return Status::success();
}

Status Kernel::handle_gui_taskbar_launcher(gui::TaskbarApp app)
{
    switch (app)
    {
        case gui::TaskbarApp::debug_shell:
            if (auto status = sync_gui_credentials_from_surface(gui_module_.compositor().active_surface());
                !status.ok())
            {
                return status;
            }
            return debug_shell_.show_gui();
        case gui::TaskbarApp::file_manager:
            if (auto status = sync_gui_credentials_from_surface(gui_module_.compositor().active_surface());
                !status.ok())
            {
                return status;
            }
            return open_file_manager(posix_.getcwd(), false);
        case gui::TaskbarApp::task_monitor:
            if (auto status = sync_gui_credentials_from_surface(gui_module_.compositor().active_surface());
                !status.ok())
            {
                return status;
            }
            return open_task_manager();
        case gui::TaskbarApp::none:
            return Status::success();
    }
    return Status::success();
}

bool Kernel::flush_transmit_backlog_locked()
{
    smp::check_held(net_stack_, "Kernel::flush_transmit_backlog_locked");
    auto* owner = network_device(*this);
    if (!owner)
    {
        return transmit_backlog_.empty();
    }
    return transmit_backlog_.flush(
        [&](std::span<const std::byte> frame)
        {
            return native_ethernet_executor_.datagram_submission(
                sent_frame(owner->network_try_transmit(*this, frame), frame.size())
            );
        }
    );
}

Status Kernel::transmit_datagram(std::span<const std::byte> frame)
{
    const net::ServiceScope net_service{net::ServiceScope::Access::update};
    if (native_shutdown_pending() || shutdown_admission_closed_)
    {
        return Status::denied("transmit admission is closed");
    }
    auto* owner = network_device(*this);
    if (!owner)
    {
        return Status::not_initialized("native UDP transmitter is unavailable");
    }
    Status offered;
    usize available;
    bool queued;
    {
        // Try-transmit under net_stack: the NIC's ring takes the frame now or
        // it waits in the backlog, behind any older one (spec 4.13).
        const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
        offered = transmit_backlog_.offer(
            frame,
            [&](std::span<const std::byte> bytes)
            {
                return native_ethernet_executor_.datagram_submission(
                    sent_frame(owner->network_try_transmit(*this, bytes), bytes.size())
                );
            }
        );
        available = transmit_backlog_.available();
        queued = !transmit_backlog_.empty();
    }
    // An offer can also drain older frames. Retirement cannot undo an accepted send.
    if (native_udp_.configured())
    {
        static_cast<void>(publish_udp_admission(available));
    }
    // The poller offers the backlog again on its next pass.
    if (offered && queued)
    {
        interrupt::post_event(interrupt::EventSource::network);
    }
    return offered;
}

Kernel::NetworkStatistics Kernel::network_statistics()
{
    const net::ServiceScope service;
    const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
    const auto& backlog = transmit_backlog_;
    return {
        native_tcp_waits_.stats(),
        backlog.direct(),
        backlog.queued(),
        backlog.flushed(),
        backlog.refused(),
        backlog.dropped(),
        backlog.size()
    };
}

// Read inside CPU 0's idle window, after socket calls and the last link pass.
u64 Kernel::network_deadline()
{
    const net::ServiceScope net_service;
    const auto link = native_ethernet_executor_.state();
    if (shutdown_admission_closed_ || link.retired || !native_udp_executor_.status())
    {
        return ~u64{0};
    }
    const bool queued = transmit_backlog().pending;
    if (native_tcp_.pending_closes() || link.receive_backlog || (queued && link.credit))
    {
        return 0;
    }
    const auto now = native_tcp_.now();
    const bool attached = native_udp_.configured();
    // A driven ring publishes credit by IRQ. An undriven link must poll RX.
    const auto output_after = attached && !link.credit ? ~u64{0} : u64{0};
    u64 next = native_tcp_.endpoints().next_deadline(output_after);
    const auto take = [&](u64 due)
    {
        if (due < next)
        {
            next = due;
        }
    };
    if (queued)
    {
        // A full ring: look again soon, its interrupt may be lost.
        take(now + 10);
    }
    if (attached)
    {
        if (!network_sampled_)
        {
            return 0;
        }
        if (!interrupt::event_driven(interrupt::EventSource::network))
        {
            take(now + 10);
        }
        if (network_interface_.control_pending())
        {
            take(output_after);
        }
        if (auto due = network_interface_.next_deadline())
        {
            take(*due);
        }
        take(network_probe_.next_deadline());
    }
    constexpr u64 ns_per_ms = 1'000'000;
    return next > ~u64{0} / ns_per_ms ? ~u64{0} : next * ns_per_ms;
}

Status Kernel::poll_network()
{
    smp::rcu_checkpoint();
    // The link poller is network service work (net/service_gate.hpp): it runs
    // without the kernel lock once native userland started (WP7a).
    const net::ServiceScope net_service;
    if (native_shutdown_pending() || shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (network_poll_active_)
    {
        return Status::busy("Ethernet poll is not reentrant");
    }
    bool backlog{};
    {
        // Frames a send could not hand to the NIC go first, in order; what
        // the ring still refuses is offered again after this pass reaped it.
        const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
        backlog = !flush_transmit_backlog_locked();
    }

    struct PollScope
    {
        bool& active;

        explicit PollScope(bool& value)
            : active(value)
        {
            active = true;
        }

        ~PollScope()
        {
            active = false;
        }
    } scope{network_poll_active_};

    // A pass that cannot serve the link (retired, or not configured yet) drops
    // the network source's post: a NIC interrupt or a receive backlog would
    // otherwise leave it pending and keep the kernel loop from idling again.
    const auto drop_post = [] { interrupt::discard_event(interrupt::EventSource::network); };
    const auto observer = native_udp_executor_.state();
    if (observer.failed)
    {
        drop_post();
        return retire_native_link(Status{observer.failure_cause, "UDP shared link observer is retired"});
    }
    const auto existing = native_ethernet_executor_.state();
    if (existing.retired)
    {
        drop_post();
        return retire_native_link(Status{existing.cause, "common Ethernet link is retired"});
    }
    if (!network_probe_queried_ && extension())
    {
        // A distribution that asks for the link probe gets its link brought up
        // at the first pass, before any socket call would.
        network_probe_queried_ = true;
        auto plan = extension()->network_probe(*this);
        if (plan && activate_network())
        {
            network_probe_.arm(plan.value());
        }
    }
    u64 now = native_tcp_.now();
    if (native_tcp_clock_generation_ || native_udp_.configured())
    {
        auto sampled = native_tcp_now();
        if (!sampled)
        {
            return sampled.status();
        }
        now = sampled.value();
    }

    struct Transport
    {
        Kernel& kernel;

        Result<net::NativeUdpTransmitState> reap(usize budget)
        {
            auto* extension = network_device(kernel);
            return extension
                       ? extension->network_poll_transmit(kernel, budget)
                       : Result<net::NativeUdpTransmitState>{Status::unsupported("native UDP extension is absent")};
        }

        Result<usize> receive(std::span<std::byte> frame)
        {
            auto received = network_device(kernel)->network_receive(kernel, frame);
            if (received && received.value() && received.value() <= frame.size())
            {
                received_frame(frame.first(received.value()));
            }
            return received;
        }

        Status try_transmit(std::span<const std::byte> frame)
        {
            return sent_frame(network_device(kernel)->network_try_transmit(kernel, frame), frame.size());
        }
    } transport{*this};

    struct Iss
    {
        Kernel& kernel;

        Result<u32> operator()(net::tcp::Endpoint local, net::tcp::Endpoint peer)
        {
            return kernel.native_tcp_iss(local, peer);
        }
    } iss{*this};

    if (!native_udp_.configured())
    {
        drop_post();
        if (!native_tcp_clock_generation_)
        {
            return {};
        }
        if (auto status = native_tcp_.drain_closes(); !status)
        {
            return status;
        }
        if (auto status = native_tcp_.endpoints().tick(now); !status)
        {
            return status;
        }
        if (auto status = native_tcp_.endpoints().loopback(now, iss); !status)
        {
            return status;
        }
        return native_tcp_waits_.poll();
    }

    // FIFO admission can precede the first device sample on a driven link.
    using interrupt::EventSource;
    const bool posted = interrupt::take_event(EventSource::network);
    const net::LinkPass pass{
        posted || !network_sampled_,
        posted ? interrupt::event_wake_source(EventSource::network) : sched::WakeSource::poll,
        backlog
    };
    const auto result =
        native_ethernet_executor_.poll(native_tcp_, native_udp_, native_tcp_waits_, transport, iss, now, pass);
    user::linux_bootstrap::RouteNotifications<abi::linux_user::configured_native_profile()>::publish(*this);
    if (result && pass.device)
    {
        network_sampled_ = true;
    }
    if (native_ethernet_executor_.state().receive_backlog)
    {
        interrupt::post_event(EventSource::network);
    }
    usize available;
    {
        // The pass reaped finished transmits: the backlog gets the freed
        // ring slots now. A blocked FIFO forces another pass even without an IRQ.
        const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
        static_cast<void>(flush_transmit_backlog_locked());
        available = transmit_backlog_.available();
    }
    const auto state = native_ethernet_executor_.state();
    if (network_probe_.armed() && !state.retired)
    {
        network_probe_.step(
            network_interface_,
            native_tcp_,
            now,
            iss,
            [](std::string_view text)
            {
                if (ok_platform_console_write_char)
                {
                    for (char c : text)
                    {
                        ok_platform_console_write_char(c);
                    }
                }
            }
        );
    }
    const auto observed = publish_udp_admission(available, pass.source);
    return observed ? result : observed;
}

Status Kernel::publish_udp_admission(usize available, sched::WakeSource source)
{
    const auto state = native_ethernet_executor_.state();
    const auto observed = native_udp_executor_.observe_shared_link(
        state.credit,
        state.controls,
        state.dropped_control,
        state.credit_returns,
        state.retired ? Status{state.cause, "common Ethernet link is retired"} : Status{},
        available != 0,
        source
    );
    if (!observed)
    {
        const auto failure = native_udp_executor_.state();
        return retire_native_link(
            failure.failed ? Status{failure.failure_cause, "UDP shared link observer is retired"} : observed
        );
    }
    return {};
}

Status Kernel::retire_native_link(Status cause)
{
    // Repeated clock/poll failures preserve the original terminal owner/cause.
    const auto existing = native_ethernet_executor_.state();
    const auto observer = native_udp_executor_.state();
    if (existing.retired)
    {
        cause = Status{existing.cause, "common Ethernet link was already retired"};
    }
    else if (observer.failed)
    {
        cause = Status{observer.failure_cause, "UDP shared link observer was already retired"};
    }
    if (cause)
    {
        cause = Status::io_error("common Ethernet link retirement requires a failure cause");
    }
    const auto retired = existing.retired ? Status::io_error("TCP Ethernet executor is retired")
                                          : native_ethernet_executor_.retire(native_tcp_, native_tcp_waits_, cause);
    const auto state = native_ethernet_executor_.state();
    const auto observed =
        native_udp_executor_.observe_shared_link(0, 0, state.dropped_control, state.credit_returns, cause);
    return !observed ? observed : retired;
}

Result<u64> Kernel::native_tcp_now()
{
    auto sampled = arch::monotonic_sample();
    if (!sampled)
    {
        return retire_native_link(sampled.status());
    }
    const auto point = sampled.value();
    const u64 now = point.nanoseconds / 1000000;
    if (!point.generation || (native_tcp_clock_generation_ && point.generation != native_tcp_clock_generation_)
        || point.nanoseconds < native_tcp_last_nanoseconds_ || now < native_tcp_.now())
    {
        return retire_native_link(Status::io_error("TCP monotonic clock continuity was lost"));
    }
    native_tcp_clock_generation_ = point.generation;
    native_tcp_last_nanoseconds_ = point.nanoseconds;
    return now;
}

Status Kernel::activate_native_tcp()
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (auto status = native_udp_executor_.status(); !status)
    {
        return status;
    }
    if (auto status = native_tcp_.endpoints().status(); !status)
    {
        return status;
    }
    // IPv4 loopback is available before a distribution attaches a link.
    if (auto status = activate_network(); !status && native_udp_.configured())
    {
        return status;
    }
    auto now = native_tcp_now();
    return now ? Status{} : now.status();
}

Status Kernel::activate_network()
{
    return activate_network([] { return true; });
}

Result<u32> Kernel::native_tcp_iss(net::tcp::Endpoint local, net::tcp::Endpoint peer)
{
    if (local.address.loopback() && peer.address.loopback())
    {
        // Local tuples never leave this serialized stack, even without an RNG.
        static u32 local_sequence{};
        local_sequence += 65537;
        return local_sequence;
    }
    std::array<std::byte, 4> bytes{};
    auto acquired = posix_.getrandom(bytes);
    if (!acquired)
    {
        return acquired.status();
    }
    if (acquired.value() != bytes.size())
    {
        return Status::would_block("TCP ISS entropy acquisition was incomplete");
    }
    u32 value{};
    for (const auto byte : bytes)
    {
        value = (value << 8) | std::to_integer<u8>(byte);
    }
    return value;
}

Status Kernel::publish_cpu_topology(usize discovered, u32 online_mask)
{
    if (discovered == 0 || discovered > smp::max_cpus || (online_mask & 1) == 0
        || (discovered < 32 && (online_mask >> discovered) != 0))
    {
        return Status::invalid_argument("CPU topology does not hold the online CPUs");
    }
    if (auto status = topology_.initialize(discovered); !status.ok())
    {
        return status;
    }
    for (usize cpu = 0; cpu < discovered; ++cpu)
    {
        if ((online_mask & (u32{1} << cpu)) == 0)
        {
            continue;
        }
        const auto id = static_cast<smp::CpuId>(cpu);
        if (cpu != 0)
        {
            if (auto status = topology_.mark_starting(id); !status.ok())
            {
                return status;
            }
        }
        if (auto status = topology_.mark_online(id); !status.ok())
        {
            return status;
        }
    }
    if (auto status = scheduler_.configure_cpus(discovered); !status.ok())
    {
        return status;
    }
    return scheduler_.set_online_cpus(online_mask);
}

Status Kernel::tick()
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    ++kernel_tick_count_;

    // Each CPU schedules its own slot: a started secondary may be running a
    // native thread there right now.
    for (usize i = 0; i < topology_.cpu_count(); ++i)
    {
        const auto cpu = static_cast<smp::CpuId>(i);
        const auto* info = topology_.cpu(cpu);
        if (info == nullptr || !cpu_accepts_work(info->state) || (smp::online_cpus() > 1 && cpu != smp::current_cpu()))
        {
            continue;
        }
        auto selected = scheduler_.schedule_next_on_cpu(cpu);
        if (!selected)
        {
            if (selected.status().code() == StatusCode::would_block)
            {
                continue;
            }
            return selected.status();
        }
        if (auto status = topology_.record_schedule(cpu); !status.ok())
        {
            return status;
        }
    }

    // Scheduling records do not make GUI callbacks execute as that process.
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }
    if (auto status = debug_shell_.tick(); !status.ok())
    {
        return status;
    }
    if (!task_managers_.empty())
    {
        if (kernel_tick_count_ < task_manager_next_refresh_tick_)
        {
            return Status::success();
        }
        for (usize i = 0; i < task_managers_.size(); ++i)
        {
            if (task_managers_[i].surface_id() == 0 || task_managers_[i].process_id() == 0
                || scheduler_.find(task_managers_[i].process_id()) == nullptr)
            {
                continue;
            }
            if (auto status = task_managers_[i].refresh(gui_module_.compositor(), *this); !status.ok())
            {
                return status;
            }
        }
        if (auto status = reconcile_task_managers(); !status.ok())
        {
            return status;
        }
        task_manager_next_refresh_tick_ = kernel_tick_count_ + task_manager_refresh_interval_ticks;
    }
    return Status::success();
}

Status Kernel::sync_gui_credentials_from_surface(gui::SurfaceId surface)
{
    if (surface == 0)
    {
        return Status::success();
    }
    if (debug_shell_.owns_surface(surface))
    {
        return debug_shell_.handle_surface_changed(surface);
    }
    if (auto manager = find_file_manager_by_surface(surface))
    {
        active_file_manager_index_ = manager.value();
        return posix_.set_credentials(file_managers_[manager.value()].credentials());
    }
    if (auto monitor = find_task_manager_by_surface(surface))
    {
        active_task_manager_index_ = monitor.value();
        return posix_.set_credentials(task_managers_[monitor.value()].credentials());
    }
    if (auto status = extension_surface_action(surface, ExtensionSurfaceAction::focus);
        status.code() != StatusCode::not_found)
    {
        return status;
    }
    return Status::success();
}

Status Kernel::handle_gui_window_event(gui::WindowEvent event)
{
    switch (event.kind)
    {
        case gui::WindowEventKind::none:
            return Status::success();
        case gui::WindowEventKind::close_request:
            return handle_gui_close_request(event.surface_id);
        case gui::WindowEventKind::resized:
        case gui::WindowEventKind::maximized:
        case gui::WindowEventKind::restored:
            return handle_gui_surface_changed(event.surface_id);
        case gui::WindowEventKind::minimized:
            clear_gui_close_attempt(event.surface_id);
            if (debug_shell_.owns_surface(event.surface_id))
            {
                return debug_shell_.handle_surface_changed(event.surface_id);
            }
            if (auto manager = find_file_manager_by_surface(event.surface_id))
            {
                active_file_manager_index_ = manager.value();
                return file_managers_[manager.value()].handle_surface_changed(gui_module_.compositor(), vfs_);
            }
            if (auto monitor = find_task_manager_by_surface(event.surface_id))
            {
                active_task_manager_index_ = monitor.value();
                return gui_module_.compositor().present();
            }
            if (auto status = extension_surface_action(event.surface_id, ExtensionSurfaceAction::refresh);
                status.code() != StatusCode::not_found)
            {
                return status;
            }
            return Status::success();
    }
    return Status::success();
}

Status Kernel::handle_gui_close_request(gui::SurfaceId surface)
{
    auto& compositor = gui_module_.compositor();
    if (!compositor.surface_info(surface))
    {
        clear_gui_close_attempt(surface);
        return Status::success();
    }

    Status status = Status::success();
    if (debug_shell_.owns_surface(surface))
    {
        status = debug_shell_.close_surface_window(surface);
    }
    else if (auto manager = find_file_manager_by_surface(surface))
    {
        status = close_file_manager_at(manager.value(), true, true);
    }
    else if (auto monitor = find_task_manager_by_surface(surface))
    {
        status = close_task_manager_at(monitor.value(), true, true);
    }
    else if (
        auto handled = extension_surface_action(surface, ExtensionSurfaceAction::close);
        handled.code() != StatusCode::not_found
    )
    {
        status = handled;
    }
    else
    {
        status = compositor.close_surface(surface);
        if (status.ok())
        {
            static_cast<void>(compositor.present());
        }
    }
    if (!status.ok() && status.code() != StatusCode::not_found)
    {
        return status;
    }
    if (!compositor.surface_info(surface))
    {
        clear_gui_close_attempt(surface);
        return Status::success();
    }
    return note_ignored_gui_close(surface);
}

Status Kernel::handle_gui_surface_changed(gui::SurfaceId surface)
{
    clear_gui_close_attempt(surface);
    if (debug_shell_.owns_surface(surface))
    {
        return debug_shell_.handle_surface_changed(surface);
    }
    if (auto manager = find_file_manager_by_surface(surface))
    {
        active_file_manager_index_ = manager.value();
        return file_managers_[manager.value()].handle_surface_changed(gui_module_.compositor(), vfs_);
    }
    if (auto monitor = find_task_manager_by_surface(surface))
    {
        active_task_manager_index_ = monitor.value();
        return task_managers_[monitor.value()].refresh(gui_module_.compositor(), *this);
    }
    if (auto status = extension_surface_action(surface, ExtensionSurfaceAction::refresh);
        status.code() != StatusCode::not_found)
    {
        return status;
    }
    return gui_module_.compositor().present();
}

Status Kernel::force_close_gui_surface(gui::SurfaceId surface)
{
    if (debug_shell_.owns_surface(surface))
    {
        return debug_shell_.close_surface_window(surface);
    }
    if (auto manager = find_file_manager_by_surface(surface))
    {
        return close_file_manager_at(manager.value(), true, true);
    }
    if (auto monitor = find_task_manager_by_surface(surface))
    {
        return close_task_manager_at(monitor.value(), true, true);
    }
    if (auto status = extension_surface_action(surface, ExtensionSurfaceAction::close);
        status.code() != StatusCode::not_found)
    {
        return status;
    }
    auto& compositor = gui_module_.compositor();
    if (compositor.surface_info(surface))
    {
        if (auto status = compositor.close_surface(surface); !status.ok())
        {
            return status;
        }
        return compositor.present();
    }
    return Status::success();
}

Status Kernel::note_ignored_gui_close(gui::SurfaceId surface)
{
    for (auto& attempt : gui_close_attempts_)
    {
        if (attempt.surface == surface)
        {
            ++attempt.count;
            if (attempt.count >= 3)
            {
                clear_gui_close_attempt(surface);
                return force_close_gui_surface(surface);
            }
            if (attempt.count == 2 && attempt.prompt_surface == 0)
            {
                return show_force_close_prompt(surface);
            }
            return Status::success();
        }
    }
    return gui_close_attempts_.push_back(GuiCloseAttempt{.surface = surface, .prompt_surface = 0, .count = 1});
}

Result<fs::FileBuffer> Kernel::read_external_module_file(std::string_view path)
{
    auto file = vfs_.read_file(path);
    if (file || file.status().code() != StatusCode::not_found || config_.extension == nullptr)
    {
        return file;
    }
    return config_.extension->read_package(*this, path);
}

Status Kernel::start_extension()
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }
    return config_.extension == nullptr ? gui_module_.compositor().present() : config_.extension->start(*this);
}

Status Kernel::refresh_extension(bool focus)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }
    return config_.extension == nullptr ? gui_module_.compositor().present() : config_.extension->refresh(*this, focus);
}

Status Kernel::extension_surface_action(gui::SurfaceId surface, ExtensionSurfaceAction action)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (auto status = posix_.activate(0); !status.ok())
    {
        return status;
    }
    return config_.extension == nullptr ? Status::not_found("surface is not extension-owned")
                                        : config_.extension->surface_action(*this, surface, action);
}

Status Kernel::load_external_kernel_module(std::string_view path)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (arch_ == nullptr)
    {
        return Status::not_initialized("kernel architecture is not selected");
    }
    // The first word of a driver package's manifest. Its code runs in a domain of its own.
    if (auto magic = native_module_loader().file_magic(path); magic && magic.value() == 0x58454c4c)
    {
#if defined(OK_LIBLINUX_NET)
        return domain::load_driver(*this, path);
#else
        return Status::unsupported("this kernel has no driver domain");
#endif
    }
    // Native ELF modules are placed, relocated and initialized by the kernel
    // loader; Linux .ko images (no .ok_module descriptor) remain unsupported.
    if (auto elf = native_module_loader().file_is_elf(path); elf && elf.value())
    {
        auto loaded = native_module_loader().load_file(path);
        if (!loaded && loaded.status().code() == StatusCode::exec_format)
        {
            return Status::unsupported("ELF image is not a native module of this kernel");
        }
        return loaded.status();
    }
    auto file = read_external_module_file(path);
    if (!file)
    {
        return file.status();
    }
    ModuleImageLoader loader;
    auto image =
        loader.parse(std::span<const std::byte>{file.value().data.data(), file.value().size}, arch_->architecture());
    if (!image)
    {
        return image.status();
    }
    if (image.value().format != ModuleImageFormat::okmod)
    {
        return Status::unsupported("executable module loading and relocation are not implemented");
    }
    if (config_.extension == nullptr)
    {
        return Status::unsupported("executable module loading and relocation are not implemented");
    }
    return config_.extension->load_package(*this, path, image.value());
}

Status Kernel::show_force_close_prompt(gui::SurfaceId surface)
{
    auto& compositor = gui_module_.compositor();
    auto desktop = compositor.desktop_bounds();
    if (!desktop)
    {
        return desktop.status();
    }
    const gui::Rect bounds{
        .x = static_cast<i32>(desktop.value().width > 260 ? (desktop.value().width - 260) / 2 : 8),
        .y = static_cast<i32>(desktop.value().height > 70 ? (desktop.value().height - 70) / 2 : 8),
        .width = desktop.value().width > 260 ? 260u : desktop.value().width,
        .height = desktop.value().height > 70 ? 70u : desktop.value().height
    };
    auto prompt = compositor.create_surface(bounds, "force-close");
    if (!prompt)
    {
        return prompt.status();
    }
    if (auto status = compositor.fill(prompt.value(), 0xff201018u); !status.ok())
    {
        return status;
    }
    if (auto status = compositor.draw_text(prompt.value(), 2, 2, "close ignored", 0xffffcc66u, 0xff201018u);
        !status.ok())
    {
        return status;
    }
    if (auto status =
            compositor.draw_text(prompt.value(), 2, 4, "click close again to force", 0xffd8f3ffu, 0xff201018u);
        !status.ok())
    {
        return status;
    }
    for (auto& attempt : gui_close_attempts_)
    {
        if (attempt.surface == surface)
        {
            attempt.prompt_surface = prompt.value();
            break;
        }
    }
    return compositor.present();
}

void Kernel::clear_gui_close_attempt(gui::SurfaceId surface)
{
    auto& compositor = gui_module_.compositor();
    for (usize i = 0; i < gui_close_attempts_.size();)
    {
        if (gui_close_attempts_[i].surface != surface && gui_close_attempts_[i].prompt_surface != surface)
        {
            ++i;
            continue;
        }
        const auto prompt = gui_close_attempts_[i].prompt_surface;
        if (prompt != 0 && prompt != surface && compositor.state() == gui::GuiState::running
            && compositor.surface_info(prompt))
        {
            static_cast<void>(compositor.destroy_surface(prompt));
        }
        static_cast<void>(gui_close_attempts_.erase_at(i));
    }
}

Result<sched::ProcessId> Kernel::create_ui_process(
    std::string_view name,
    uptr entry,
    uptr stack_top,
    user::Credentials credentials
)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    auto process = credentials.kernel_space
                       ? scheduler_.create_process(name, arch_->make_kernel_context(entry, stack_top))
                       : scheduler_.create_user_process(
                             name,
                             arch_->make_user_context(
                                 arch::UserEntry{
                                     .instruction_pointer = entry,
                                     .stack_pointer = stack_top,
                                     .argument = 0,
                                 }
                             )
                         );
    if (!process)
    {
        return process.status();
    }
    if (auto status = scheduler_.set_credentials(process.value(), credentials); !status.ok())
    {
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    if (auto status = scheduler_.set_runnable(process.value()); !status.ok())
    {
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    return process.value();
}

Result<usize> Kernel::find_file_manager_by_surface(gui::SurfaceId surface) const
{
    for (usize i = 0; i < file_managers_.size(); ++i)
    {
        if (file_managers_[i].surface_id() == surface)
        {
            return i;
        }
    }
    return Status::not_found("file manager surface not found");
}

Result<usize> Kernel::find_file_manager_by_process(sched::ProcessId pid) const
{
    for (usize i = 0; i < file_managers_.size(); ++i)
    {
        if (file_managers_[i].process_id() == pid)
        {
            return i;
        }
    }
    return Status::not_found("file manager process not found");
}

Result<usize> Kernel::find_task_manager_by_surface(gui::SurfaceId surface) const
{
    for (usize i = 0; i < task_managers_.size(); ++i)
    {
        if (task_managers_[i].surface_id() == surface)
        {
            return i;
        }
    }
    return Status::not_found("task monitor surface not found");
}

Result<usize> Kernel::find_task_manager_by_process(sched::ProcessId pid) const
{
    for (usize i = 0; i < task_managers_.size(); ++i)
    {
        if (task_managers_[i].process_id() == pid)
        {
            return i;
        }
    }
    return Status::not_found("task monitor process not found");
}

Status Kernel::close_file_manager_at(usize index, bool kill_process, bool notify_shell)
{
    if (index >= file_managers_.size())
    {
        return Status::invalid_argument("file manager window index out of range");
    }
    auto& manager = file_managers_[index];
    const auto process = manager.process_id();
    const auto surface = manager.surface_id();
    if (surface != 0)
    {
        clear_gui_close_attempt(surface);
    }
    if (auto status = manager.close(gui_module_.compositor()); !status.ok() && status.code() != StatusCode::not_found)
    {
        manager.mark_closed();
        return status;
    }
    if (kill_process && process != 0 && scheduler_.find(process) != nullptr)
    {
        static_cast<void>(scheduler_.kill_process(process));
    }
    if (notify_shell && process != 0)
    {
        debug_shell_.notify_process_exit(process);
    }
    const auto previous_active = active_file_manager_index_;
    if (auto status = file_managers_.erase_at(index); !status.ok())
    {
        return status;
    }
    if (file_managers_.empty())
    {
        active_file_manager_index_ = gui::max_gui_surfaces;
    }
    else if (previous_active == index)
    {
        active_file_manager_index_ = index < file_managers_.size() ? index : file_managers_.size() - 1;
    }
    else if (previous_active > index)
    {
        active_file_manager_index_ = previous_active - 1;
    }
    else if (previous_active < file_managers_.size())
    {
        active_file_manager_index_ = previous_active;
    }
    else
    {
        active_file_manager_index_ = file_managers_.size() - 1;
    }
    return Status::success();
}

Status Kernel::close_all_file_managers()
{
    for (usize i = file_managers_.size(); i != 0; --i)
    {
        if (auto status = close_file_manager_at(i - 1, true, true); !status.ok())
        {
            return status;
        }
    }
    inactive_file_manager_.mark_closed();
    active_file_manager_index_ = gui::max_gui_surfaces;
    return Status::success();
}

Status Kernel::reconcile_file_managers()
{
    auto& compositor = gui_module_.compositor();
    for (usize i = 0; i < file_managers_.size();)
    {
        const auto surface = file_managers_[i].surface_id();
        const auto process = file_managers_[i].process_id();
        const bool surface_alive = surface != 0 && compositor.surface_info(surface);
        const bool process_alive = process != 0 && scheduler_.find(process) != nullptr;
        if (surface_alive && process_alive)
        {
            ++i;
            continue;
        }
        if (process_alive)
        {
            static_cast<void>(scheduler_.kill_process(process));
        }
        if (surface_alive)
        {
            static_cast<void>(file_managers_[i].close(compositor));
        }
        if (process != 0)
        {
            debug_shell_.notify_process_exit(process);
        }
        const auto removed = i;
        static_cast<void>(file_managers_.erase_at(i));
        if (active_file_manager_index_ > removed)
        {
            --active_file_manager_index_;
        }
    }
    if (file_managers_.empty())
    {
        active_file_manager_index_ = gui::max_gui_surfaces;
    }
    else if (active_file_manager_index_ >= file_managers_.size())
    {
        active_file_manager_index_ = file_managers_.size() - 1;
    }
    return Status::success();
}

Status Kernel::reconcile_task_managers()
{
    auto& compositor = gui_module_.compositor();
    for (usize i = 0; i < task_managers_.size();)
    {
        const auto surface = task_managers_[i].surface_id();
        const auto process = task_managers_[i].process_id();
        const bool surface_alive = surface != 0 && compositor.surface_info(surface);
        const bool process_alive = process != 0 && scheduler_.find(process) != nullptr;
        if (surface_alive && process_alive)
        {
            ++i;
            continue;
        }
        if (process_alive)
        {
            static_cast<void>(scheduler_.kill_process(process));
        }
        if (surface_alive)
        {
            static_cast<void>(task_managers_[i].close(compositor));
        }
        if (process != 0)
        {
            debug_shell_.notify_process_exit(process);
        }
        const auto removed = i;
        static_cast<void>(task_managers_.erase_at(i));
        if (active_task_manager_index_ > removed)
        {
            --active_task_manager_index_;
        }
    }
    if (task_managers_.empty())
    {
        active_task_manager_index_ = gui::max_gui_surfaces;
        task_manager_next_refresh_tick_ = 0;
    }
    else if (active_task_manager_index_ >= task_managers_.size())
    {
        active_task_manager_index_ = task_managers_.size() - 1;
    }
    return Status::success();
}

Status Kernel::open_file_manager(std::string_view path, bool foreground_shell_child)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    if (auto status = reconcile_file_managers(); !status.ok())
    {
        return status;
    }
    if (file_managers_.full())
    {
        return Status::overflow("file manager window table is full");
    }
    const auto credentials = posix_.user_credentials();
    FixedString<sched::max_process_name> process_name;
    if (auto status = process_name.assign("fm:"); !status.ok())
    {
        return status;
    }
    if (auto status = process_name.append(user_label_for(user_space_, credentials)); !status.ok())
    {
        return status;
    }

    const auto process_offset = scheduler_.process_count() * 0x1000;
    auto process =
        create_ui_process(process_name.view(), 0x7000 + process_offset, 0xe000 + process_offset, credentials);
    if (!process)
    {
        return process.status();
    }

    apps::KernelFileManager manager;
    if (auto status = manager.open(gui_module_.compositor(), vfs_, path, credentials, process.value()); !status.ok())
    {
        static_cast<void>(manager.close(gui_module_.compositor()));
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    if (auto status = file_managers_.push_back(manager); !status.ok())
    {
        static_cast<void>(manager.close(gui_module_.compositor()));
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    active_file_manager_index_ = file_managers_.size() - 1;
    if (foreground_shell_child)
    {
        if (auto status = debug_shell_.start_foreground_process(process.value()); !status.ok())
        {
            static_cast<void>(close_file_manager_at(active_file_manager_index_, true, true));
            return status;
        }
    }
    return Status::success();
}

Status Kernel::open_task_manager(bool foreground_shell_child, std::string_view program_name)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    if (!booted_)
    {
        return Status::not_initialized("kernel is not booted");
    }
    if (auto status = reconcile_task_managers(); !status.ok())
    {
        return status;
    }
    if (task_managers_.full())
    {
        return Status::overflow("task monitor window table is full");
    }

    const auto credentials = posix_.user_credentials();
    FixedString<sched::max_process_name> process_name;
    if (auto status = process_name.assign(program_name == "top" ? "top:" : "tm:"); !status.ok())
    {
        return status;
    }
    if (auto status = process_name.append(user_label_for(user_space_, credentials)); !status.ok())
    {
        return status;
    }

    const auto process_offset = scheduler_.process_count() * 0x1000;
    auto process =
        create_ui_process(process_name.view(), 0x7800 + process_offset, 0xf000 + process_offset, credentials);
    if (!process)
    {
        return process.status();
    }

    const auto program = program_name == "top" ? apps::TaskMonitorProgram::top : apps::TaskMonitorProgram::task_manager;
    apps::KernelTaskManager manager;
    if (auto status = manager.open(gui_module_.compositor(), *this, credentials, process.value(), program);
        !status.ok())
    {
        static_cast<void>(manager.close(gui_module_.compositor()));
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    if (auto status = task_managers_.push_back(manager); !status.ok())
    {
        static_cast<void>(manager.close(gui_module_.compositor()));
        static_cast<void>(scheduler_.kill_process(process.value()));
        return status;
    }
    active_task_manager_index_ = task_managers_.size() - 1;
    task_manager_next_refresh_tick_ = kernel_tick_count_ + 1;
    if (foreground_shell_child)
    {
        if (auto status = debug_shell_.start_foreground_process(process.value()); !status.ok())
        {
            static_cast<void>(close_task_manager_at(active_task_manager_index_, true, true));
            return status;
        }
    }
    return Status::success();
}

Status Kernel::close_file_manager()
{
    if (active_file_manager_index_ >= file_managers_.size())
    {
        return Status::success();
    }
    return close_file_manager_at(active_file_manager_index_, true, true);
}

Status Kernel::close_task_manager()
{
    if (active_task_manager_index_ >= task_managers_.size())
    {
        return Status::success();
    }
    return close_task_manager_at(active_task_manager_index_, true, true);
}

Status Kernel::close_task_manager_at(usize index, bool kill_process, bool notify_shell)
{
    if (index >= task_managers_.size())
    {
        return Status::invalid_argument("task monitor window index out of range");
    }
    auto& manager = task_managers_[index];
    const auto process = manager.process_id();
    const auto surface = manager.surface_id();
    if (surface != 0)
    {
        clear_gui_close_attempt(surface);
    }
    if (auto status = manager.close(gui_module_.compositor()); !status.ok() && status.code() != StatusCode::not_found)
    {
        manager.mark_closed();
        return status;
    }
    if (kill_process && process != 0 && scheduler_.find(process) != nullptr)
    {
        static_cast<void>(scheduler_.kill_process(process));
    }
    if (notify_shell && process != 0)
    {
        debug_shell_.notify_process_exit(process);
    }
    const auto previous_active = active_task_manager_index_;
    if (auto status = task_managers_.erase_at(index); !status.ok())
    {
        return status;
    }
    if (task_managers_.empty())
    {
        active_task_manager_index_ = gui::max_gui_surfaces;
        task_manager_next_refresh_tick_ = 0;
    }
    else if (previous_active == index)
    {
        active_task_manager_index_ = index < task_managers_.size() ? index : task_managers_.size() - 1;
    }
    else if (previous_active > index)
    {
        active_task_manager_index_ = previous_active - 1;
    }
    else if (previous_active < task_managers_.size())
    {
        active_task_manager_index_ = previous_active;
    }
    else
    {
        active_task_manager_index_ = task_managers_.size() - 1;
    }
    return Status::success();
}

Status Kernel::close_all_task_managers()
{
    for (usize i = task_managers_.size(); i != 0; --i)
    {
        if (auto status = close_task_manager_at(i - 1, true, true); !status.ok())
        {
            return status;
        }
    }
    inactive_task_manager_.mark_closed();
    active_task_manager_index_ = gui::max_gui_surfaces;
    task_manager_next_refresh_tick_ = 0;
    return Status::success();
}

Status Kernel::focus_file_manager()
{
    if (active_file_manager_index_ >= file_managers_.size())
    {
        return Status::not_initialized("file manager surface is not open");
    }
    return focus_file_manager_at(active_file_manager_index_);
}

Status Kernel::focus_file_manager_at(usize index)
{
    auto& compositor = gui_module_.compositor();
    if (index >= file_managers_.size())
    {
        return Status::invalid_argument("file manager window index out of range");
    }
    active_file_manager_index_ = index;
    auto& manager = file_managers_[index];
    const auto surface = manager.surface_id();
    if (surface == 0)
    {
        return Status::not_initialized("file manager surface is not open");
    }
    auto info = compositor.surface_info(surface);
    if (!info)
    {
        return close_file_manager_at(index, true, true);
    }
    if (info.value().window_state == gui::WindowState::minimized)
    {
        if (auto status = compositor.restore_surface(surface); !status.ok())
        {
            return status;
        }
    }
    else if (auto status = compositor.raise_surface(surface); !status.ok())
    {
        return status;
    }
    return manager.handle_surface_changed(compositor, vfs_);
}

Status Kernel::focus_task_manager()
{
    if (active_task_manager_index_ >= task_managers_.size())
    {
        return Status::not_initialized("task monitor surface is not open");
    }
    return focus_task_manager_at(active_task_manager_index_);
}

Status Kernel::focus_task_manager_at(usize index)
{
    auto& compositor = gui_module_.compositor();
    if (index >= task_managers_.size())
    {
        return Status::invalid_argument("task monitor window index out of range");
    }
    active_task_manager_index_ = index;
    auto& manager = task_managers_[index];
    const auto surface = manager.surface_id();
    if (surface == 0)
    {
        return Status::not_initialized("task monitor surface is not open");
    }
    auto info = compositor.surface_info(surface);
    if (!info)
    {
        return close_task_manager_at(index, true, true);
    }
    if (info.value().window_state == gui::WindowState::minimized)
    {
        if (auto status = compositor.restore_surface(surface); !status.ok())
        {
            return status;
        }
    }
    else if (auto status = compositor.raise_surface(surface); !status.ok())
    {
        return status;
    }
    return manager.refresh(compositor, *this);
}

Status Kernel::close_debug_gui()
{
    if (auto status = close_all_task_managers(); !status.ok())
    {
        return status;
    }
    if (auto status = close_all_file_managers(); !status.ok())
    {
        return status;
    }
    if (auto status = debug_shell_.close_all_gui(); !status.ok())
    {
        return status;
    }
    auto& compositor = gui_module_.compositor();
    if (!shutdown_admission_closed_ && compositor.state() == gui::GuiState::running)
    {
        return refresh_extension(true);
    }
    return Status::success();
}

Status Kernel::request_power_action(SystemPowerAction action)
{
    if (action != SystemPowerAction::halt && action != SystemPowerAction::poweroff
        && action != SystemPowerAction::reboot)
    {
        return Status::invalid_argument("invalid power action");
    }
    // The native shutdown adapter must prove retirement and storage sealing.
    return Status::unsupported("synchronized shutdown is not available");
}

Status Kernel::kill_process(sched::ProcessId pid)
{
    if (pid == 0)
    {
        return Status::invalid_argument("process id must be non-zero");
    }
    const auto* process = scheduler_.find(pid);
    bool native_resources =
        process && (process->resources().native_space.root || !process->resources().native_pages.empty());
    if (process)
    {
        for (const auto& thread : process->thread_records())
        {
            native_resources |= thread.native_active || thread.entry_stack.pool || thread.kernel_stack_top;
        }
    }
    const bool native_linux = process && process->resources().personality == sched::UserPersonality::linux
                              && process->state() != sched::ProcessState::created;
    const bool native_owner = process && process->execution() == sched::ProcessExecution::user_process
                              && process->state() != sched::ProcessState::created && native_resources;
    const bool shell_process = debug_shell_.owns_process(pid);
    const auto file_manager_process = find_file_manager_by_process(pid);
    const auto task_manager_process = find_task_manager_by_process(pid);
    if (native_linux || native_owner)
    {
        // A group with a thread on a CPU, or a transition in flight, exits by
        // itself (the kill never waits): its parent or the orphan sweep reaps it.
        const auto terminated = user::native::terminate_native_process(*this, pid, 9);
        if (!terminated && terminated.code() != StatusCode::interrupted)
        {
            return terminated;
        }
        // Native administrative cleanup retains its immediate-erase policy,
        // after the checked completion has rebound adopted child lineage.
        if (terminated && !native_linux)
        {
            if (auto status = scheduler_.reap_process(pid); !status)
            {
                return status;
            }
        }
    }
    else
    {
        if (native_resources)
        {
            // A failed native service must not block unrelated GUI/model tasks.
            // Native owners still require checked cleanup before immediate erase.
            user::native::release_process(*this, pid);
            if (auto status = user::native::runtime_status(); !status)
            {
                return status;
            }
        }
        if (auto status = scheduler_.kill_process(pid); !status)
        {
            return status;
        }
    }

    if (shell_process)
    {
        if (auto status = debug_shell_.close_process_window(pid);
            !status.ok() && status.code() != StatusCode::not_found)
        {
            return status;
        }
    }
    debug_shell_.notify_process_exit(pid);
    if (file_manager_process)
    {
        if (auto status = close_file_manager_at(file_manager_process.value(), false, false);
            !status.ok() && status.code() != StatusCode::not_found)
        {
            return status;
        }
    }
    if (task_manager_process)
    {
        if (auto status = close_task_manager_at(task_manager_process.value(), false, false);
            !status.ok() && status.code() != StatusCode::not_found)
        {
            return status;
        }
    }
    if (!shutdown_admission_closed_ && config_.extension != nullptr)
    {
        if (auto status = config_.extension->process_exited(*this, pid); !status.ok())
        {
            return status;
        }
    }
    return shutdown_admission_closed_ ? Status{} : supervise_daemons();
}

Status Kernel::supervise_daemons()
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission is closed");
    }
    StaticVector<driver::DriverManager::DriverProcessRestart, driver::max_drivers> driver_restarts;
    if (auto status = drivers_.supervise_kernel_processes(driver_restarts); !status.ok())
    {
        return status;
    }
    for (const auto& restart : driver_restarts)
    {
        if (auto status = log_daemon_restart("driver", restart.process_name.view(), restart.previous_pid, restart.pid);
            !status.ok())
        {
            return status;
        }
    }

    StaticVector<ModuleManager::ModuleProcessRestart, max_kernel_modules> module_restarts;
    if (auto status = kernel_modules_.supervise_kernel_processes(module_restarts); !status.ok())
    {
        return status;
    }
    for (const auto& restart : module_restarts)
    {
        if (auto status = log_daemon_restart("module", restart.process_name.view(), restart.previous_pid, restart.pid);
            !status.ok())
        {
            return status;
        }
    }
    if (!module_restarts.empty())
    {
        if (auto status = refresh_extension(false); !status.ok())
        {
            return status;
        }
    }
    return Status::success();
}

std::string_view Kernel::record_oom(const memory::Victim& victim)
{
    auto& line = pending_oom_;
    static_cast<void>(line.assign("Out of memory: killed pid="));
    static_cast<void>(append_unsigned(line, victim.pid));
    static_cast<void>(line.append(" pages="));
    static_cast<void>(append_unsigned(line, victim.pages));
    static_cast<void>(line.append(victim.score < 0 ? " score=-" : " score="));
    static_cast<void>(append_unsigned(line, victim.score < 0 ? -victim.score : victim.score));
    static_cast<void>(console_driver_.write(line.view()));
    static_cast<void>(console_driver_.write("\n"));
    // The log writer has already run this turn. Request its next pass.
    smp::return_work[0].post();
    return line.view();
}

void Kernel::flush_oom_log()
{
    if (pending_oom_.size() && memory_.frames().available())
    {
        static_cast<void>(append_kernel_log_line(pending_oom_.view()));
        pending_oom_.clear();
    }
}

Status Kernel::ensure_kernel_log_file()
{
    auto stat = vfs_.stat("/tmp/kernel.log");
    if (stat)
    {
        return Status::success();
    }
    if (stat.status().code() != StatusCode::not_found)
    {
        return stat.status();
    }
    return vfs_.create("/tmp/kernel.log", fs::NodeType::regular);
}

Status Kernel::append_kernel_log_line(std::string_view line)
{
    auto file = vfs_.read_file("/tmp/kernel.log");
    if (!file)
    {
        if (file.status().code() == StatusCode::not_found)
        {
            return Status::success();
        }
        return file.status();
    }

    FixedString<fs::max_file_data + 1> buffer;
    for (usize i = 0; i < file.value().size; ++i)
    {
        if (auto status = buffer.append(std::to_integer<char>(file.value().data[i])); !status.ok())
        {
            return status;
        }
    }
    if (buffer.size() + line.size() + 1 > fs::max_file_data)
    {
        buffer.clear();
        if (auto status = buffer.append("[kernel log truncated]\n"); !status.ok())
        {
            return status;
        }
    }
    if (auto status = buffer.append(line); !status.ok())
    {
        return status;
    }
    if (auto status = buffer.append('\n'); !status.ok())
    {
        return status;
    }
    return vfs_.write_file("/tmp/kernel.log", bytes_for(buffer.view()));
}

Status Kernel::log_boot_line(std::string_view line)
{
    if (auto status = console_driver_.write(line); !status.ok())
    {
        return status;
    }
    if (auto status = console_driver_.write("\n"); !status.ok())
    {
        return status;
    }
    if (auto status = append_kernel_log_line(line); !status.ok())
    {
        return status;
    }
    return display_driver_.write_line(line);
}

Status Kernel::log_daemon_restart(
    std::string_view kind,
    std::string_view process_name,
    sched::ProcessId previous_pid,
    sched::ProcessId pid
)
{
    FixedString<160> line;
    if (auto status = line.assign("[ daemon ] "); !status.ok())
    {
        return status;
    }
    if (auto status = line.append(kind); !status.ok())
    {
        return status;
    }
    if (auto status = line.append(": restarted "); !status.ok())
    {
        return status;
    }
    if (auto status = line.append(process_name); !status.ok())
    {
        return status;
    }
    if (auto status = line.append(" pid="); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(line, previous_pid); !status.ok())
    {
        return status;
    }
    if (auto status = line.append(" -> "); !status.ok())
    {
        return status;
    }
    if (auto status = append_unsigned(line, pid); !status.ok())
    {
        return status;
    }
    return log_boot_line(line.view());
}

Status Kernel::register_builtin_interrupts(driver::TimerDriver& timer)
{
    return interrupts_.register_callback(
        32,
        "timer",
        &timer,
        [](void* context, arch::TrapFrame&)
        {
            static_cast<driver::TimerDriver*>(context)->tick();
            return Status::success();
        }
    );
}

Status Kernel::shutdown_drain_transmit(usize& abandoned)
{
    net::check_service_gate("shutdown transmit drain");
    // The poller has stopped. Packets handed to Ethernet already left these caches.
    const usize held = network_interface_.arp().pending() + network_interface_.neighbours().pending();
    auto* active = network_device(*this);
    u64 dropped{};
    bool empty{};
    {
        const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
        dropped = transmit_backlog_.dropped();
        empty = transmit_backlog_.empty();
    }
    usize pending{};
    Status status{};
    if (active && (native_udp_.configured() || !empty))
    {
        Status submission{};
        constexpr usize samples = 65536;
        for (usize left = samples; left; --left)
        {
            status = active->shutdown_transmit_idle(*this, pending);
            if (!submission)
            {
                // Count owners accepted before the failed submission.
                status = submission;
                break;
            }
            if (!status && status.code() != StatusCode::would_block)
            {
                break;
            }
            if (empty && status && !pending)
            {
                break;
            }
            // Reserve the last sample to account for every submission.
            if (left == 1)
            {
                // The NIC reset retires what the device never took, as it does
                // the receive buffers. Lost frames say nothing about storage.
                status = {};
                break;
            }
            {
                const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
                empty = transmit_backlog_.flush(
                    [&](std::span<const std::byte> frame)
                    {
                        if (!submission)
                        {
                            return submission;
                        }
                        const auto sent = sent_frame(active->network_try_transmit(*this, frame), frame.size());
                        if (!sent && sent.code() != StatusCode::would_block)
                        {
                            submission = sent;
                        }
                        return sent;
                    }
                );
            }
            smp::serve_while_spinning();
            arch::ArchOperations::spin_pause();
        }
    }
    const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
    transmit_backlog_.flush([](auto) { return Status::busy("shutdown abandoned queued frame"); });
    abandoned = held + pending + static_cast<usize>(transmit_backlog_.dropped() - dropped);
    return status;
}

Status Kernel::shutdown_preflight_producers(bool revalidating)
{
    if (!booted_)
    {
        return Status::not_initialized("shutdown kernel is not booted");
    }
    if (shutdown_admission_closed_)
    {
        return Status::busy("kernel producer boundary is unavailable");
    }
    // One hold from the owner checks to the extension's answer: no socket can
    // open between them. PREPARE runs on PID 1's deadline and only tries; the
    // drained inspection waits.
    const net::ServiceScope net_service(revalidating ? net::ServiceEntry::wait : net::ServiceEntry::attempt);
    if (!net_service.held())
    {
        return Status::busy("a network call is still in service");
    }
    if (network_poll_active_)
    {
        return Status::busy("kernel producer boundary is unavailable");
    }
    // A configured link, an activated observer, the network clock and idle
    // UDP endpoints are state, not work: closing admission stops the
    // poller, native retirement and the resource drain close endpoints
    // (shutdown_verify_producers_stopped), and the extension answers for
    // its NIC in its own preflight.
    if (!native_udp_.status() || !native_udp_executor_.status() || native_ethernet_executor_.state().retired)
    {
        return Status::unsupported("a retired network link is not shutdown-qualified");
    }
    // Last release marks the slot closing even before its FIN reaches the wire.
    // A socket can still own a connection in TIME_WAIT after shutdown(SHUT_WR).
    const auto tcp = native_tcp_.endpoints().pools();
    if (native_tcp_.active_streams() || native_tcp_waits_.records() || tcp.connections != tcp.retiring || tcp.listeners
        || tcp.prepared || tcp.retired)
    {
        return Status::unsupported("active TCP owners are not shutdown-qualified");
    }
    {
        const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack_);
        if (!transmit_backlog_.empty() && (revalidating || !native_udp_.configured() || !network_device(*this)))
        {
            return Status::busy("accepted datagrams still wait for the NIC");
        }
    }
    driver::Driver* const expected[]{
        &console_driver_,
        &timer_driver_,
        &null_block_driver_,
        &ram_block_driver_,
        &virtio_block_driver_,
        &display_driver_,
        &virtio_gpu_driver_,
        &keyboard_driver_,
        &mouse_driver_,
        &pci_bus_driver_,
        &usb_xhci_driver_,
        &usb_keyboard_driver_,
        &usb_mouse_driver_
    };
    if (auto status = ok_platform_shutdown_input(false); !status)
    {
        return status;
    }
    if (!revalidating)
    {
        // Retirement itself waits for it (shutdown_stop_producers).
        if (auto status = display::settle_rescue_console(false); !status)
        {
            return status;
        }
    }
    if (auto status = drivers_.shutdown_preflight(expected); !status)
    {
        return status;
    }
    if (auto status = kernel_modules_.shutdown_preflight(); !status)
    {
        return status;
    }
    // The extension inspects link state that the unlocked poller can change.
    if (auto status = native_module_loader().shutdown_preflight(revalidating); !status)
    {
        return status;
    }
    auto* active = extension();
    if (!active)
    {
        return {};
    }
    if (!revalidating)
    {
        return active->shutdown_capability(*this);
    }
    return active->shutdown_preflight(*this);
}

Status Kernel::shutdown_close_admission()
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("kernel shutdown admission was already closed");
    }
    // A secondary can still be in a bottom half outside its runtime step.
    // Hotplug waits for that pass to finish and acknowledges the park.
#if defined(OK_ARCH_SMP_START)
    for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
    {
        const auto bit = u32{1} << cpu;
        if (smp::online_mask() & bit)
        {
            if (auto status = smp::stop_secondary_cpu(*this, cpu); !status)
            {
                return status;
            }
        }
        else if ((smp::started_mask() & bit) && !arch::smp::parked(cpu, smp::cpu_record(cpu).hardware_id))
        {
            return Status::busy("shutdown found an unparked secondary CPU");
        }
    }
#endif
#if defined(OK_LIBLINUX_NET)
    if (auto status = domain::stop_domains(); !status)
    {
        return status;
    }
#endif
    if (auto status = arch::close_shutdown_interrupt_admission(); !status)
    {
        return status;
    }
    if (auto status = interrupt::retire_platform_irqs(); !status)
    {
        return status;
    }
    shutdown_admission_closed_ = true;
    if (auto status = drivers_.close_shutdown_admission(); !status)
    {
        return status;
    }
    if (auto status = kernel_modules_.close_shutdown_admission(); !status)
    {
        return status;
    }
    return scheduler_.close_shutdown_admission();
}

Status Kernel::shutdown_stop_producers()
{
    if (!shutdown_admission_closed_ || shutdown_stop_started_)
    {
        return Status::denied("kernel producer retirement is not admitted");
    }
    shutdown_stop_started_ = true;
    {
        // COMMIT stopped the poller and accounted for held packets. Only
        // ownerless TCP slots survived revalidation. Retire without sending.
        const net::ServiceScope net_service;
        if (network_interface_.configured())
        {
            if (auto status = network_interface_.set_up(false); !status)
            {
                return status;
            }
        }
        if (auto status = native_tcp_.endpoints().retire(); !status)
        {
            return status;
        }
    }
    if (audio::lifecycle)
    {
        // An output touches only its own buffers, which stay allocated. One that
        // does not stop must not cost the files: seal them, then report it.
        shutdown_playback_ = audio::lifecycle.shutdown();
    }
    if (auto status = ok_platform_shutdown_input(true); !status)
    {
        return status;
    }
    if (auto* active = extension())
    {
        if (auto status = active->shutdown_stop_producers(*this); !status)
        {
            return status;
        }
    }
    if (auto status = native_module_loader().shutdown_stop(); !status)
    {
        return status;
    }
    // Every display module has stopped. A descriptor the device still owns is
    // an unretired producer; a refused request left none.
    if (auto status = display::settle_rescue_console(true); status.code() == StatusCode::busy)
    {
        return status;
    }
    if (auto status = close_debug_gui(); !status)
    {
        return status;
    }
    // Stop each registered module once. shutdown_all would call stop again in
    // current modules, which cannot be used as a second cleanup attempt.
    if (auto status = kernel_modules_.stop_all(); !status)
    {
        return status;
    }
    if (auto status = drivers_.stop_shutdown_producers(); !status)
    {
        return status;
    }
    shutdown_producers_stopped_ = true;
    return {};
}

Status Kernel::shutdown_playback_status() const
{
    return shutdown_playback_;
}

Status Kernel::shutdown_verify_producers_stopped() const
{
    if (!shutdown_admission_closed_ || !shutdown_producers_stopped_ || network_poll_active_)
    {
        return Status::busy("kernel producers have not retired");
    }
    {
        const net::ServiceScope net_service;
        if (native_udp_.active_sockets())
        {
            return Status::busy("UDP endpoints outlived resource drain");
        }
        if (native_tcp_.endpoints().pools().connections)
        {
            return Status::busy("TCP connections outlived resource drain");
        }
    }
    if (!scheduler_.shutdown_admission_closed())
    {
        return Status::busy("scheduler admission remains open");
    }
    // Native owner teardown runs after the last bounded reclaim.
    return display::settle_rescue_console(false);
}

template <usize KernelSize, usize Memory, usize Files, usize Scheduler, usize Posix, usize Network>
void KernelLayout<KernelSize, Memory, Files, Scheduler, Posix, Network>::agreed() noexcept
{
}

template struct KernelLayout<
    sizeof(Kernel),
    sizeof(memory::MemoryManager),
    sizeof(fs::VirtualFileSystem),
    sizeof(sched::Scheduler),
    sizeof(posix::PosixService),
    sizeof(net::EthernetInterface)>;

} // namespace ok
