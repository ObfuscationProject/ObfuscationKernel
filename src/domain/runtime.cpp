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
constinit std::array<Resident, places> residents{};
constinit bool trials{};

namespace
{
Kernel* system_kernel{};
Kernel* attached{};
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
            wake(Place::network);
        }
        return result;
    }

    Result<usize> network_receive(Kernel&, std::span<std::byte> bytes) override
    {
        auto result = port.receive(bytes);
        if (port.emptied())
        {
            wake(Place::network);
        }
        return result;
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

void report(std::string_view kind, End end, u64 calls, std::string_view text)
{
    constexpr std::array<std::string_view, 9>
        names{"none", "stopped", "refused", "protocol", "fault", "timeout", "device", "unsafe", "quarantined"};
    log("OK_LIBLINUX ");
    log(kind);
    log("_end=");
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

Result<PciDevice> find_function(Bytes manifest, u32 matches)
{
    for (usize i = 0;; ++i)
    {
        const auto device = settle([&] { return native_module_pci_device(i); });
        if (!device)
        {
            if (device.status().code() == StatusCode::no_device)
            {
                continue;
            }
            return device;
        }
        const auto& d = device.value();
        if (d.header)
        {
            continue;
        }
        const u32 id = u32{d.device} << 16 | d.vendor, subsystem = arch::pci_config_read(d.address, 0x2c);
        for (u32 j = 0; j < matches; ++j)
        {
            const auto match = pci_match(manifest, j);
            if (match.id == id && (match.subsystem == ~0u || match.subsystem == subsystem)
                && !((d.class_code ^ match.class_code) & match.class_mask))
            {
                return device;
            }
        }
    }
}

void announce(const PciDevice& device)
{
    constexpr char digits[] = "0123456789abcdef";
    const auto hex = [&](u32 value, unsigned width)
    {
        while (width)
        {
            const char digit = digits[(value >> (4 * --width)) & 15];
            log({&digit, 1});
        }
    };
    log("OK_LIBLINUX pci=");
    hex(device.address.bus, 2);
    log(":");
    hex(device.address.slot, 2);
    log(".");
    hex(device.address.function, 1);
    log(" id=");
    hex(device.vendor, 4);
    log(":");
    hex(device.device, 4);
    log(" dma=unprotected\n");
}

namespace
{
Status start_worker(Kernel& kernel, Place place)
{
    auto& own = resident(place);
    if (own.registered)
    {
        return Status::busy("the driver domain is in use");
    }
    if (place == Place::network && (kernel.native_udp().configured() || kernel.network_interface().configured()))
    {
        return Status::busy("the Ethernet link has a driver");
    }
    if (!arch::execution::initialize() || !arch::initialize_clock() || !interrupt::start_platform_irqs())
    {
        return Status::unsupported("driver domain needs platform interrupts and a clock");
    }
    system_kernel = &kernel;
    own.progress = {};
    if (auto status = create_worker(place); !status)
    {
        return status;
    }
    own.registered = true;
    return {};
}

Status stop_worker(Place place)
{
    auto& own = resident(place);
    if (!own.registered)
    {
        return {};
    }
    const auto status = join_worker(place);
    own.registered = false;
    return status;
}

// Lets the workers run until the condition holds or the time is over.
template <class Condition>
bool await(Condition condition, u64 patience)
{
    const auto started = arch::monotonic_nanoseconds();
    while (started && !condition())
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() - started.value() > patience)
        {
            return false;
        }
        interrupt::service_slice_interrupts();
        static_cast<void>(sched::run_kernel_tasks());
    }
    return static_cast<bool>(started);
}

// A monitor may be ready a little later than its card. Without one the desktop does without this display.
void offer_first_picture()
{
    static_cast<void>(await([] { return graphics_service()->has_picture(); }, 1'000'000'000));
    offer_screen();
}
} // namespace

Status load_driver(Kernel& kernel, std::string_view path)
{
    auto& loader = native_module_loader();
    auto file = loader.stage_file(path, package_charges);
    if (!file)
    {
        return file.status();
    }
    const Bytes bytes{reinterpret_cast<const u8*>(file.value().bytes.data()), file.value().bytes.size()};
    Status status = Status::exec_format("driver package is too short");
    usize head = 64;
    if (bytes.size() > head && (bytes[20] & LL_PCI))
    {
        // The matches follow, at most 256 of 16 bytes. Admission checks the rest of the word.
        head += (bytes[24] | (usize{bytes[25]} << 8)) * sizeof(ll_pci_match);
    }
    const auto place = bytes.size() > 20 && (bytes[20] & LL_GRAPHICS) ? Place::graphics : Place::network;
    auto& own = resident(place);
    const bool free = !own.registered;
    if (!free)
    {
        status = Status::busy("the driver domain is in use");
    }
    else if (bytes.size() > head)
    {
        // Whoever may load kernel code vouches for the file. A restart accepts only the same bytes.
        own.loaded = {bytes.subspan(head), bytes.first(head), {.authority = Authority::exact}};
        own.loaded.policy.image = sha256(own.loaded.file);
        own.loaded.policy.manifest = sha256(own.loaded.manifest);
        status = start_worker(kernel, place);
    }
    if (status)
    {
        // A real card needs much longer to come up than a virtual queue.
        const u64 patience = own.loaded.pci() ? 10'000'000'000 : 2'000'000'000;
        auto& progress = own.progress;
        static_cast<void>(await([&] { return progress.attached || progress.ended; }, patience));
        if (progress.attached)
        {
            if (place == Place::graphics)
            {
                offer_first_picture();
            }
            return {};
        }
        static_cast<void>(stop_worker(place));
        status = Status::no_device("the driver did not take a device");
    }
    if (free)
    {
        own.loaded = {};
    }
    static_cast<void>(loader.release_staged(file.value(), package_charges));
    return status;
}

void load_boot_drivers(Kernel& kernel)
{
    for (const auto path : boot_drivers)
    {
        if (!native_module_loader().file_magic(path))
        {
            continue;
        }
        const auto status = kernel.load_external_kernel_module(path);
        log(status ? "OK_LIBLINUX package=loaded\n" : "OK_LIBLINUX package=refused reason=");
        if (!status)
        {
            log(status.message());
            log("\n");
        }
    }
}

#if defined(OK_ENABLE_TEST_POINTS)
namespace
{
// The PCI fixture against QEMU's teaching device, before any network driver runs.
void run_trials(Kernel& kernel)
{
    trials = true;
    if (start_worker(kernel, Place::network))
    {
        if (!await([] { return resident(Place::network).progress.ended; }, 20'000'000'000))
        {
            log("OK_LIBLINUX pci=late\n");
        }
        static_cast<void>(stop_worker(Place::network));
    }
    trials = false;
}
} // namespace
#endif

void start_network(Kernel& kernel)
{
#if !defined(OK_LIBLINUX_DRIVER)
    // A distribution loads the driver it wants. The fixture is for the kernel's own boot check.
    if (kernel.extension() != nullptr)
    {
        return;
    }
#endif
#if defined(OK_ENABLE_TEST_POINTS)
    run_trials(kernel);
#endif
#if defined(OK_LIBLINUX_DRIVER) && defined(OK_ENABLE_TEST_POINTS)
    if (select(Place::graphics, 0).graphics())
    {
        const auto& progress = resident(Place::graphics).progress;
        if (start_worker(kernel, Place::graphics)
            && await([&] { return progress.attached || progress.ended; }, 20'000'000'000) && progress.attached)
        {
            offer_first_picture();
            static_cast<void>(check_graphics());
        }
        return;
    }
#endif
    if (!start_worker(kernel, Place::network))
    {
        log("OK_LIBLINUX net=unavailable\n");
        return;
    }
    static_cast<void>(sched::run_kernel_tasks());
#if defined(OK_ENABLE_TEST_POINTS)
    // Run the normal Ethernet pass before standalone debug exit. Address
    // detection waits up to a second before it sends the first frame. The
    // peer in the test runner then asks for echoes.
    // A real card may need seconds before its driver attaches.
    const auto& progress = resident(Place::network).progress;
    static_cast<void>(await(
        [&]
        {
            if (progress.failed || progress.ended)
            {
                return true;
            }
            if (progress.attached)
            {
                static_cast<void>(kernel.poll_network());
            }
            const bool live = progress.timer && progress.irq && progress.transmitted
                              && kernel.native_udp().interface()->stats().echo_replies >= 128;
            if (live)
            {
                log("OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128\n");
            }
            return live;
        },
        20'000'000'000
    ));
#endif
}

bool network_running()
{
    const auto& own = resident(Place::network);
    return own.registered && own.progress.attached && !own.progress.failed;
}

Status stop_domains()
{
    auto status = stop_worker(Place::graphics);
    const auto network = stop_worker(Place::network);
    return status ? network : status;
}
} // namespace ok::domain
#endif
