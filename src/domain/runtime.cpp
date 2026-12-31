#if defined(OK_LIBLINUX_NET)
#include "runtime.hpp"

#include "ok/arch/execution.hpp"
#include "ok/core/kernel.hpp"
#include "ok/sched/kernel_task_loop.hpp"

extern "C" void ok_platform_console_write_char(char);

namespace ok::domain
{
constinit Port port{};
constinit Progress progress{};

namespace
{
Kernel* system_kernel{};
Kernel* attached{};
bool registered{};

// Selected only by the Ethernet service. Storage and session ownership stay
// with the original extension, including during COMMIT.
class Adapter final : public KernelExtension
{
public:
    Status network_try_transmit(Kernel&, std::span<const std::byte> bytes) override
    {
        auto result = port.try_transmit(bytes);
        if (result)
        {
            wake();
        }
        return result;
    }

    Result<usize> network_receive(Kernel&, std::span<std::byte> bytes) override
    {
        return port.receive(bytes);
    }

    Result<net::NativeUdpTransmitState> network_poll_transmit(Kernel&, usize budget) override
    {
        return port.reap(budget);
    }

    Status shutdown_transmit_idle(Kernel&, usize& pending) override
    {
        return port.shutdown_transmit_idle(pending);
    }

    Status shutdown_storage_capability(fs::VirtualFileSystem&, SystemPowerAction) override
    {
        return unrelated();
    }

    Status shutdown_storage_preflight(fs::VirtualFileSystem&, SystemPowerAction) override
    {
        return unrelated();
    }

    Status shutdown_storage_seal(fs::VirtualFileSystem&, const ShutdownStorageBarrier&) override
    {
        return unrelated();
    }

    Status shutdown_capability(Kernel&) override
    {
        return unrelated();
    }

    Status shutdown_preflight(Kernel&) override
    {
        return unrelated();
    }

    Status shutdown_stop_producers(Kernel&) override
    {
        return unrelated();
    }

private:
    static Status unrelated()
    {
        return Status::unsupported("Ethernet adapter only");
    }
};
} // namespace

KernelExtension* network_device(Kernel& kernel)
{
    static Adapter adapter;
    return attached == &kernel ? &adapter : kernel.extension();
}

bool connect(Port& device)
{
    if (system_kernel->native_udp().configured() || system_kernel->network_interface().configured()
        || !system_kernel->native_udp().configure(device.config()))
    {
        return false;
    }
    attached = system_kernel;
    interrupt::drive_events(interrupt::EventSource::network);
    return true;
}

void log(std::string_view text)
{
    for (char ch : text)
    {
        ok_platform_console_write_char(ch);
    }
}

void start_network(Kernel& kernel)
{
    if (registered || kernel.native_udp().configured() || !arch::execution::initialize() || !arch::initialize_clock()
        || !interrupt::start_platform_irqs())
    {
        log("OK_LIBLINUX net=unavailable\n");
        return;
    }
    system_kernel = &kernel;
    if (!create_worker())
    {
        log("OK_LIBLINUX net=no-task\n");
        return;
    }
    registered = true;
    static_cast<void>(sched::run_kernel_tasks());
#if defined(OK_ENABLE_TEST_POINTS)
    // Run the normal Ethernet pass before standalone debug exit. Address
    // detection waits up to a second before it sends the first frame. The
    // peer in the test runner then asks for echoes.
    const auto started = arch::monotonic_nanoseconds();
    while (started && progress.attached && !progress.failed)
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() - started.value() > 20'000'000'000)
        {
            break;
        }
        static_cast<void>(kernel.poll_network());
        interrupt::service_slice_interrupts();
        static_cast<void>(sched::run_kernel_tasks());
        if (progress.timer && progress.irq && progress.transmitted
            && kernel.native_udp().interface()->stats().echo_replies >= 128)
        {
            log("OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128\n");
            break;
        }
    }
#endif
}

bool network_running()
{
    return registered && progress.attached && !progress.failed;
}

Status stop_network()
{
    if (!registered)
    {
        return {};
    }
    const auto status = join_worker();
    registered = false;
    return status;
}
} // namespace ok::domain
#endif
