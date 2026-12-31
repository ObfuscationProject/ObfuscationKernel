#if defined(OK_LIBLINUX_NET)
#include "runtime.hpp"

#include "ok/arch/execution.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/sched/kernel_task_loop.hpp"

extern "C" void ok_platform_console_write_char(char);

namespace ok::domain
{
constinit Port port{};
constinit Progress progress{};
constinit Package loaded{};

namespace
{
Kernel* system_kernel{};
Kernel* attached{};
bool registered{};
constinit memory::ChargeAccount package_charges{};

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

memory::FrameAllocator& frames()
{
    return system_kernel->memory().frames();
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

void report(End end, u64 calls, std::string_view text)
{
    constexpr std::array<std::string_view, 9>
        names{"none", "stopped", "refused", "protocol", "fault", "timeout", "device", "unsafe", "quarantined"};
    log("OK_LIBLINUX net_end=");
    log(names[static_cast<usize>(end)]);
    log(" calls=");
    std::array<char, 20> digits{};
    usize first = digits.size();
    do
    {
        digits[--first] = static_cast<char>('0' + calls % 10);
        calls /= 10;
    } while (calls);
    log({digits.data() + first, digits.size() - first});
    if (!text.empty())
    {
        log(" text=\"");
        log(text);
        log("\"");
    }
    log("\n");
}

namespace
{
Status start_worker(Kernel& kernel)
{
    if (registered || kernel.native_udp().configured() || kernel.network_interface().configured())
    {
        return Status::busy("the Ethernet link has a driver");
    }
    if (!arch::execution::initialize() || !arch::initialize_clock() || !interrupt::start_platform_irqs())
    {
        return Status::unsupported("driver domain needs platform interrupts and a clock");
    }
    system_kernel = &kernel;
    progress = {};
    if (auto status = create_worker(); !status)
    {
        return status;
    }
    registered = true;
    return {};
}
} // namespace

Status load_network_driver(Kernel& kernel, std::string_view path)
{
    if (registered)
    {
        return Status::busy("the driver domain is in use");
    }
    auto& loader = native_module_loader();
    auto file = loader.stage_file(path, package_charges);
    if (!file)
    {
        return file.status();
    }
    const Bytes bytes{reinterpret_cast<const u8*>(file.value().bytes.data()), file.value().bytes.size()};
    Status status = Status::exec_format("driver package is too short");
    if (bytes.size() > 64)
    {
        // Whoever may load kernel code vouches for the file. A restart accepts only the same bytes.
        loaded = {bytes.subspan(64), bytes.first(64), {.authority = Authority::exact}};
        loaded.policy.image = sha256(loaded.file);
        loaded.policy.manifest = sha256(loaded.manifest);
        status = start_worker(kernel);
    }
    if (status)
    {
        const auto started = arch::monotonic_nanoseconds();
        while (started && !progress.attached && !progress.ended)
        {
            const auto now = arch::monotonic_nanoseconds();
            if (!now || now.value() - started.value() > 2'000'000'000)
            {
                break;
            }
            interrupt::service_slice_interrupts();
            static_cast<void>(sched::run_kernel_tasks());
        }
        if (progress.attached)
        {
            return {};
        }
        static_cast<void>(stop_network());
        status = Status::no_device("the driver did not take a network device");
    }
    loaded = {};
    static_cast<void>(loader.release_staged(file.value(), package_charges));
    return status;
}

void load_boot_driver(Kernel& kernel)
{
    if (!native_module_loader().file_magic(boot_driver))
    {
        return;
    }
    const auto status = kernel.load_external_kernel_module(boot_driver);
    log(status ? "OK_LIBLINUX package=loaded\n" : "OK_LIBLINUX package=refused reason=");
    if (!status)
    {
        log(status.message());
        log("\n");
    }
}

void start_network(Kernel& kernel)
{
#if !defined(OK_LIBLINUX_DRIVER)
    // A distribution loads the driver it wants. The fixture is for the kernel's own boot check.
    if (kernel.extension() != nullptr)
    {
        return;
    }
#endif
    if (!start_worker(kernel))
    {
        log("OK_LIBLINUX net=unavailable\n");
        return;
    }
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
