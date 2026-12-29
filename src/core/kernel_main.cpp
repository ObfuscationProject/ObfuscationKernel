#include "ok/arch/arch.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/arch/terminal_power.hpp"
#include "ok/audio/node.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/core/entry.hpp"
#include "ok/core/native_shutdown.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/hotplug.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/user/runtime.hpp"
#include "ok/window/node.hpp"

#include <string_view>

#if defined(OK_LIBLINUX)
#include "../domain/boot.hpp"
#endif

namespace
{

extern "C" void ok_platform_console_init();
extern "C" void ok_platform_console_write_char(char value);
extern "C" void ok_platform_display_clear();
extern "C" void ok_platform_display_write_char(char value);
extern "C" void ok_platform_debug_exit(ok::u32 code);
extern "C" void ok_platform_halt();
extern "C" void ok_platform_poll_idle() __attribute__((weak));
extern "C" int ok_platform_input_poll();
extern "C" int ok_platform_console_poll() __attribute__((weak));
bool native_userland_started{};

void platform_write(std::string_view text)
{
    for (const auto value : text)
    {
        ok_platform_console_write_char(value);
        ok_platform_display_write_char(value);
    }
}

[[maybe_unused]] void debug_write(void*, std::string_view text)
{
    for (char value : text)
    {
        ok_platform_console_write_char(value);
    }
}

// The interrupt report before the shutdown line, once the service runs.
void report_interrupts()
{
    if (native_userland_started)
    {
        ok::user::native::report_interrupts();
    }
}

[[noreturn]] void halt_forever()
{
    for (;;)
    {
        ok_platform_halt();
    }
}

void desktop_idle()
{
    if (ok_platform_poll_idle != nullptr)
    {
        ok_platform_poll_idle();
    }
}

} // namespace

namespace ok::detail
{
[[maybe_unused, noreturn]] void desktop_loop(bool show_shell)
{
    if (show_shell)
    {
        static_cast<void>(ok::ok_debug_shell_show_gui());
    }
    const auto shutdown_boundary = []
    {
        NativeShutdownBoundary boundary;
        auto action = ok_advance_native_shutdown(boundary);
        if (action && action.value() == SystemPowerAction::none)
        {
            return;
        }
        const auto loss = native_shutdown_loss();
        if (loss.frames || loss.stages)
        {
            const auto number = [](u64 value)
            {
                char digits[20];
                auto* end = digits + sizeof(digits);
                auto* begin = end;
                do
                {
                    *--begin = static_cast<char>('0' + value % 10);
                    value /= 10;
                } while (value);
                platform_write({begin, static_cast<std::size_t>(end - begin)});
            };
            platform_write("OK_SHUTDOWN abandoned_frames=");
            number(loss.frames);
            platform_write(" abandoned_stages=");
            number(loss.stages);
            platform_write("\n");
        }
        if (!action)
        {
            platform_write("OK_SHUTDOWN clean=0 failed=");
            platform_write(action.status().message());
            platform_write("\n");
            arch::terminal_power_action(consume_failed_shutdown(boundary));
        }
        report_interrupts();
        const bool clean = !user::native::shutdown_data_lost();
        if (action.value() == SystemPowerAction::halt)
        {
            platform_write(clean ? "OK_SHUTDOWN clean=1 action=halt\n" : "OK_SHUTDOWN clean=0 action=halt\n");
        }
        else if (action.value() == SystemPowerAction::reboot)
        {
            platform_write(clean ? "OK_SHUTDOWN clean=1 action=reboot\n" : "OK_SHUTDOWN clean=0 action=reboot\n");
        }
        else if (action.value() == SystemPowerAction::poweroff)
        {
            platform_write(clean ? "OK_SHUTDOWN clean=1 action=poweroff\n" : "OK_SHUTDOWN clean=0 action=poweroff\n");
        }
        else
        {
            arch::terminal_power_action(SystemPowerAction::none);
        }
        arch::terminal_power_action(action.value());
    };
    // Device interrupts and the idle wait need the native backend's trap
    // vectors, so the native runtime starts the interrupt service before it
    // mounts the root.
    ok::u64 ui_tick_counter = 0;
    bool audio_pending = false;
    for (;;)
    {
        shutdown_boundary();
        // Bottom halves and the link poller need no kernel lock once native
        // userland runs (WP7a): a line's handlers run on one CPU at a time
        // and the poller holds the network service gate. Boot and the
        // smp_unlocked=n arm keep them under it.
#if defined(OK_BKL_DISPATCH_FORCED)
        constexpr bool forced = true;
#else
        constexpr bool forced = false;
#endif
        const bool unlocked = native_userland_started && !forced;
        if (unlocked)
        {
            ok::smp::bkl_unlock();
        }
        if (!native_shutdown_pending() && ok::audio::drain_pending())
        {
            // Keep accepting IRQs without halting on a possibly stopped timer.
            ok::interrupt::service_slice_interrupts();
        }
        else
        {
            static_cast<void>(ok::interrupt::drain_platform_irqs());
        }
        if (!native_shutdown_pending())
        {
            if (ok::audio::lifecycle)
            {
                const bool notified = ok::interrupt::take_event(ok::interrupt::EventSource::audio) || audio_pending;
                if (notified || ok::audio::drain_pending())
                {
                    audio_pending = !ok::audio::poll_device(notified);
                }
            }
            else
            {
                ok::interrupt::discard_event(ok::interrupt::EventSource::audio);
            }
        }
        // Retain link failure in the executor; unrelated tasks keep running.
        if (!native_shutdown_pending())
        {
            static_cast<void>(ok::ok_poll_network());
        }
        // Module kernel tasks, timers and RCU work (GPU plan K1 rows 8 to
        // 11): CPU 0 is the task CPU; tasks run outside the kernel lock once
        // native userland runs, like the bottom halves above.
        const bool tasks_worked = !native_shutdown_pending() && ok::sched::run_kernel_tasks();
        // One deferred storage slice per turn, outside task and timer callbacks.
        // A task may have committed shutdown or completed the pending request.
        if (auto now = ok::arch::monotonic_nanoseconds(); now && !native_shutdown_pending())
        {
            if (auto status = ok::fs::run_storage_housekeeping(now.value()); !status)
            {
                platform_write("OK_STORAGE_HOUSEKEEPING failed=");
                platform_write(status.message());
                platform_write("\n");
            }
        }
        if (unlocked)
        {
            ok::interrupt::lock_kernel_serving_interrupts();
        }
        ok::sched::idle_window.reviewing_clock();
        static_cast<void>(ok::ok_step_userland());
        shutdown_boundary();
        // User CPU hotplug: one request from /sys/devices/system/cpu per pass.
        if (native_userland_started)
        {
            static_cast<void>(ok::smp::hotplug_service_pass());
        }
#if defined(OK_SMP_HOTPLUG_TEST)
        // Debug knob: cycles the highest secondary CPU while userland runs.
        if (native_userland_started)
        {
            ok::smp::hotplug_test_pass();
        }
#endif
        if (!ok::ok_userland_status().ok())
        {
            platform_write("OK_TEST_FAIL native-runtime=");
            platform_write(ok::ok_userland_status().message());
            platform_write("\n");
            ok_platform_debug_exit(0x11u);
            halt_forever();
        }
        bool did_work =
            audio_pending || ok::audio::drain_pending() || tasks_worked || ok::sched::kernel_tasks_pending();
        // A driven source is read only after its interrupt posted it; the
        // platform posts it again while bytes remain.
        using ok::interrupt::EventSource;
        if (ok::interrupt::take_event(EventSource::console))
        {
            const int serial = ok_platform_console_poll != nullptr ? ok_platform_console_poll() : -1;
            if (serial >= 0)
            {
                // The raw byte: ICRNL in the console termios maps CR to LF.
                if (native_userland_started)
                {
                    ok::ok_userland_input(
                        static_cast<char>(serial),
                        ok::interrupt::event_wake_source(EventSource::console)
                    );
                }
                else
                {
                    static_cast<void>(ok::ok_gui_key_event(serial));
                }
                did_work = true;
            }
        }
        if (ok::interrupt::take_event(EventSource::input))
        {
            const int value = ok_platform_input_poll();
            if (value >= 0)
            {
                static_cast<void>(ok::ok_gui_key_event(value));
                did_work = true;
            }
        }
        ++ui_tick_counter;
        if ((ui_tick_counter & 0x7ffu) == 0)
        {
            static_cast<void>(ok::ok_debug_shell_tick());
            did_work = true;
        }
        // A deadline or device line ends the wait. Without a controller we poll.
        if (did_work)
        {
            ok::smp::bkl_mark_work();
        }
        bool waited = false;
        if (!did_work && !ok::interrupt::events_posted() && ok::smp::hotplug::pending() == 0)
        {
            // Other CPUs serve their threads while this one waits.
            ok::smp::bkl_unlock();
            ok::sched::idle_window.begin();
            const auto scheduler = native_userland_started ? ok::ok_userland_deadline() : ~ok::u64{0};
            const auto module = ok::sched::kernel_timer_deadline();
            const auto timers = scheduler < module ? scheduler : module;
            const auto network = ok::ok_network_deadline();
            const auto target = timers < network ? timers : network;
            if (!native_shutdown_pending() && target && (!native_userland_started || ok::ok_userland_idle())
                && !ok::sched::kernel_tasks_pending() && !ok::interrupt::events_posted() && !ok::smp::hotplug::pending()
                && !ok::audio::drain_pending() && ok::sched::idle_window.valid())
            {
                waited = ok::interrupt::idle_until_interrupt(target);
            }
            ok::sched::idle_window.end();
            if (!waited && target && !native_shutdown_pending())
            {
                if (ok::smp::rcu_enter(ok::smp::RcuMode::idle))
                {
                    desktop_idle();
                    ok::smp::rcu_resume();
                }
            }
            ok::interrupt::lock_kernel_serving_interrupts();
        }
        // Without native userland the rescue GUI's tick is paced by loop passes,
        // and an idle pass now lasts until the next interrupt: tick once per wait.
        if (waited && !native_userland_started)
        {
            static_cast<void>(ok::ok_debug_shell_tick());
        }
    }
}

} // namespace ok::detail

extern "C" void ok_platform_display_write_line(const char* text, ok::usize size)
{
    for (ok::usize i = 0; i < size; ++i)
    {
        ok_platform_display_write_char(text[i]);
    }
    ok_platform_display_write_char('\n');
}

extern "C" ok::KernelExtension* ok_boot_extension() __attribute__((weak));
extern "C" ok::fs::BootArchive ok_boot_archive() __attribute__((weak));

extern "C" [[noreturn]] void kernel_main()
{
    // The boot CPU holds the kernel lock from here on except while it idles or
    // runs user code; secondary CPUs take it once the runtime admits them.
    ok::smp::bkl_lock();
    ok::smp::bkl_mark_work();
    ok_platform_console_init();
    ok_platform_display_clear();

    ok::KernelEntryConfig config{};
    config.kernel.architecture = ok::arch::configured_architecture();
    config.kernel.extension = ok_boot_extension != nullptr ? ok_boot_extension() : nullptr;
    config.start_secondary_cpus = &ok::smp::start_secondary_cpus;

#if defined(OK_ENABLE_TEST_POINTS)
    config.mode = ok::KernelBootMode::debug;
    config.debug = ok::KernelDebugSink{.context = nullptr, .write = debug_write};
#else
    config.mode = ok::KernelBootMode::normal;
#endif

    // Boot memory is discovered once, before any translation changes.
    [[maybe_unused]] auto status = ok::user::native::prepare_memory();
    if (const auto& boot_memory = ok::boot::kernel_boot_memory(); status.ok() && boot_memory.map != nullptr)
    {
        config.kernel.physical_memory = boot_memory.map;
        config.kernel.direct_map_offset = boot_memory.direct_offset;
    }
    // The platform's poweroff and reset controls and its clock, read from the firmware
    // description the boot handoff kept, before anything else can run.
    if (status.ok())
    {
        ok::arch::discover_terminal_power([](std::string_view text) { platform_write(text); });
        ok::arch::discover_realtime_source([](std::string_view text) { platform_write(text); });
    }
#if defined(OK_LIBLINUX)
    // The boot CPU still owns every device. Retire before driver or AP admission.
    if (status.ok())
    {
        ok::smp::bkl_unlock();
        ok::domain::boot(platform_write);
        ok::smp::bkl_lock();
        ok::smp::bkl_mark_work();
    }
#endif
    if (status.ok())
    {
        status = ok::ok_kernel_entry(config);
    }
    if (status.ok() && ok_boot_archive != nullptr)
    {
        status = ok::window::start_service();
    }
    if (status.ok() && ok_boot_archive != nullptr)
    {
        auto native = ok::ok_start_userland(ok_boot_archive(), ok::window::retire_process);
        if (!native.ok())
        {
            platform_write("OK_NATIVE startup=");
            platform_write(native.message());
            platform_write("\n");
            if (native.code() != ok::StatusCode::unsupported)
            {
                status = native;
            }
        }
        else
        {
            native_userland_started = true;
        }
    }

#if defined(OK_ENABLE_TEST_POINTS)
    // Native userland is driven with console/input and GUI services. It may
    // contain persistent runnable tasks or deadlines, so never drain it first.
    if (status.ok() && native_userland_started)
    {
        ok::detail::desktop_loop(false);
    }
    ok_platform_debug_exit(status.ok() ? 0x10u : 0x11u);
    if (status.ok())
    {
        ok::detail::desktop_loop(false);
    }
#else
    // Core initialization observation precedes extension/session startup.
    // This uses the existing startup status and writes only to the console.
    debug_write(nullptr, "OK_KERNEL_BOOT scope=kernel mode=release arch=");
    debug_write(nullptr, ok::arch::ArchOperations{}.name());
    debug_write(nullptr, status.ok() ? " status=ready\n" : " status=failed\n");
    if (status.ok())
    {
        if (config.kernel.extension != nullptr)
        {
            status = ok::ok_start_boot_extension();
            for (char value : std::string_view{
                     status.ok() ? "OK_BOOT_EXTENSION boot=complete\n" : "OK_BOOT_EXTENSION boot=failed\n"
                 })
            {
                ok_platform_console_write_char(value);
            }
            if (!status.ok())
            {
                ok_platform_debug_exit(0x11u);
                halt_forever();
            }
            ok::detail::desktop_loop(false);
        }
#if defined(OK_ENABLE_KERNEL_GUI)
        ok::detail::desktop_loop(true);
#endif
    }
#endif

    halt_forever();
}

namespace
{
// Word accesses may alias any object. Volatile stores keep these loops out of libc.
using Word [[gnu::may_alias]] = ok::uptr;
constexpr ok::usize width = sizeof(Word);

ok::usize misalignment(const volatile void* p)
{
    return reinterpret_cast<ok::uptr>(p) % width;
}

template <bool backward>
void copy_bytes(volatile ok::u8* out, const ok::u8* in, ok::usize count)
{
    ok::usize done = 0;
    const auto byte = [&]()
    {
        const auto at = backward ? count - 1 : done;
        out[at] = in[at];
        ++done;
        --count;
    };
    if (misalignment(out) == misalignment(in))
    {
        while (count && misalignment(out + (backward ? count : done)))
        {
            byte();
        }
        while (count >= width)
        {
            const auto at = backward ? count - width : done;
            *reinterpret_cast<volatile Word*>(out + at) = *reinterpret_cast<const Word*>(in + at);
            done += width;
            count -= width;
        }
    }
    while (count)
    {
        byte();
    }
}
} // namespace

extern "C" void* memcpy(void* destination, const void* source, ok::usize count)
{
    copy_bytes<false>(static_cast<ok::u8*>(destination), static_cast<const ok::u8*>(source), count);
    return destination;
}

extern "C" void* memmove(void* destination, const void* source, ok::usize count)
{
    auto* out = static_cast<ok::u8*>(destination);
    const auto* in = static_cast<const ok::u8*>(source);
    if (reinterpret_cast<ok::uptr>(out) > reinterpret_cast<ok::uptr>(in))
    {
        copy_bytes<true>(out, in, count);
    }
    else
    {
        copy_bytes<false>(out, in, count);
    }
    return destination;
}

extern "C" void* memset(void* destination, int value, ok::usize count)
{
    auto* out = static_cast<volatile ok::u8*>(destination);
    const auto byte = static_cast<ok::u8>(value);
    const Word word = (~Word{0} / 255) * byte;
    while (count && misalignment(out))
    {
        *out++ = byte;
        --count;
    }
    while (count >= width)
    {
        *reinterpret_cast<volatile Word*>(out) = word;
        out += width;
        count -= width;
    }
    while (count--)
    {
        *out++ = byte;
    }
    return destination;
}

extern "C" int memcmp(const void* lhs, const void* rhs, ok::usize count)
{
    auto* left = static_cast<const volatile ok::u8*>(lhs);
    auto* right = static_cast<const volatile ok::u8*>(rhs);
    while (count)
    {
        // Only equality is independent of byte order.
        if (count >= width && !misalignment(left) && !misalignment(right)
            && *reinterpret_cast<const volatile Word*>(left) == *reinterpret_cast<const volatile Word*>(right))
        {
            left += width;
            right += width;
            count -= width;
            continue;
        }
        const int difference = *left++ - *right++;
        if (difference)
        {
            return difference;
        }
        --count;
    }
    return 0;
}

extern "C" void* memchr(const void* memory, int value, ok::usize count)
{
    const auto* bytes = static_cast<const ok::u8*>(memory);
    const auto needle = static_cast<ok::u8>(value);
    for (ok::usize i = 0; i < count; ++i)
    {
        if (bytes[i] == needle)
        {
            return const_cast<ok::u8*>(&bytes[i]);
        }
    }
    return nullptr;
}

extern "C" ok::usize strlen(const char* text)
{
    ok::usize size = 0;
    while (text[size] != '\0')
    {
        ++size;
    }
    return size;
}

extern "C" int atexit(void (*)())
{
    return 0;
}

extern "C" int __cxa_atexit(void (*)(void*), void*, void*)
{
    return 0;
}

extern "C"
{
    void* __dso_handle = nullptr;
}

extern "C" int __cxa_guard_acquire(ok::u64* guard)
{
    return (*guard & 1u) == 0 ? 1 : 0;
}

extern "C" void __cxa_guard_release(ok::u64* guard)
{
    *guard |= 1u;
}

extern "C" void __cxa_guard_abort(ok::u64*)
{
}

extern "C" void __cxa_pure_virtual()
{
    halt_forever();
}

namespace std
{

[[noreturn]] void terminate() noexcept
{
    halt_forever();
}

} // namespace std

void operator delete(void*) noexcept
{
}

void operator delete(void*, ok::usize) noexcept
{
}

void operator delete[](void*) noexcept
{
}

void operator delete[](void*, ok::usize) noexcept
{
}

namespace __cxxabiv1
{

class __class_type_info
{
public:
    virtual ~__class_type_info();
};

class __si_class_type_info : public __class_type_info
{
public:
    ~__si_class_type_info() override;
};

class __vmi_class_type_info : public __class_type_info
{
public:
    ~__vmi_class_type_info() override;
};

__class_type_info::~__class_type_info() = default;
__si_class_type_info::~__si_class_type_info() = default;
__vmi_class_type_info::~__vmi_class_type_info() = default;

} // namespace __cxxabiv1
