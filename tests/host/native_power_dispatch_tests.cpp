// Actual power dispatch/coordinator, with hosted trap/VM/storage backend seams.
#define OK_SHUTDOWN_RUNTIME_MODEL 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_NATIVE_POWER_MODEL 1
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_ENABLE_TEST_POINTS 1
#include "native_clock_model.hpp"
#include "native_power_backend_model.hpp"
#include "ok/arch/dma.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/shutdown_storage.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/uapi/window.h"
#include "ok/window/node.hpp"

#include <chrono>
#include <csetjmp>
#include <string>
#include <string_view>

namespace
{
std::string* shutdown_trace{};
} // namespace

extern "C" void ok_platform_console_write_char(char c)
{
    if (shutdown_trace)
    {
        shutdown_trace->push_back(c);
    }
}

namespace ok
{
// Seed real loader records without executing a module image.
struct HostedModuleInventory
{
    using Cache = arch::DmaCache<arch::Architecture::x86_64>;
    static inline memory::DmaCoherentBuffer dma{};
    static inline unsigned capabilities{}, preflights{}, stops{}, resets{};
    static inline bool fail_reset{}, attached{};

    static Status reset()
    {
        if (!dma.cpu)
        {
            return {};
        }
        ++resets;
        if (fail_reset)
        {
            return Status::io_error();
        }
        CHECK(native_module_loader().module_memory().dma_free_coherent<Cache>(dma));
        dma = {};
        return {};
    }

    static Status callback(ModuleShutdownPhase phase)
    {
        auto& loader = native_module_loader();
        CHECK(!loader.shutdown_preflight(false));
        CHECK(!loader.publish_device({0, 1}, ModuleDeviceClass::audio, "late", "fake", &dma));
        if (phase == ModuleShutdownPhase::stop)
        {
            ++stops;
            CHECK(!attached || resets == 1);
            if (attached && fail_reset)
            {
                return {}; // The service reports its device.
            }
            return reset();
        }
        CHECK(dma.cpu && !resets);
        ++(phase == ModuleShutdownPhase::capability ? capabilities : preflights);
        return {};
    }

    static void seed(std::string_view mode)
    {
        auto& loader = native_module_loader();
        auto& entry = loader.modules_[0];
        entry.state = NativeModuleState::initializing;
        CHECK(entry.name.assign("sound"));
        entry.generation = 1;
        const NativeModuleContext context{0, 1};
        CHECK(!native_module_register_shutdown(context, nullptr));
        if (mode != "module-unknown")
        {
            CHECK(native_module_register_shutdown(context, callback));
            CHECK(!native_module_register_shutdown(context, callback));
        }
        constexpr usize pages = 64;
        alignas(65536) static std::byte ram[pages * 4096];
        static memory::FrameMetadataStorage<pages> metadata;
        static memory::FrameAllocator frames;
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
        CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
        auto& memory = loader.module_memory();
        CHECK(memory.bind(frames, nullptr, 0));
        auto buffer = memory.dma_allocate_coherent<Cache>(0, 61440, ~u64{});
        CHECK(buffer && memory.usage(0).pages == 16);
        dma = buffer.value();
        if (mode == "module-defunct")
        {
            CHECK(!loader.discard(entry, 0, true) && entry.state == NativeModuleState::defunct);
            return;
        }
        entry.state = NativeModuleState::live;
        CHECK(!native_module_register_shutdown(context, callback));
        fail_reset = mode == "module-reset" || mode == "module-stuck";
        attached = mode == "module-attached" || mode == "module-stuck";
        if (attached)
        {
            audio::lifecycle.shutdown = reset;
        }
    }

    static void add_failure(NativeModuleLoader& loader, ModuleShutdown callback)
    {
        auto& entry = loader.modules_[1];
        CHECK(entry.name.assign("speaker"));
        entry.state = NativeModuleState::initializing;
        entry.generation = 1;
        CHECK(loader.register_shutdown({1, 1}, callback));
        entry.state = NativeModuleState::live;
    }

    static void seed(NativeModuleLoader& loader, ModuleShutdown callback)
    {
        auto& entry = loader.modules_[0];
        CHECK(entry.name.assign("keyboard"));
        entry.state = NativeModuleState::initializing;
        entry.generation = 1;
        NativeModuleContext context{0, 1};
        if (callback)
        {
            CHECK(loader.register_shutdown(context, callback));
            CHECK(!loader.register_shutdown(context, callback));
        }
        entry.state = NativeModuleState::live;
        static int device;
        CHECK(loader.publish_device(context, ModuleDeviceClass::input, "keyboard", "model", &device));
        CHECK(loader.acquire_device(ModuleDeviceClass::input, "keyboard", "model"));
    }
};
} // namespace ok

namespace
{
// The platform's rescue scanout transfer: what the device leaves of it.
struct RescueTransfer
{
    Status inspected{}, finished{};
    usize inspections{}, waits{}, after_retirement{}, busy_at{};
} rescue_transfer;
} // namespace

extern "C" Status ok_platform_display_settle(bool finish)
{
    ++(finish ? rescue_transfer.waits : rescue_transfer.inspections);
    if (!finish && native::shutdown_retirement_completed)
    {
        ++rescue_transfer.after_retirement;
        if (rescue_transfer.after_retirement == rescue_transfer.busy_at)
        {
            return Status::busy("hosted transfer after native retirement");
        }
    }
    return finish ? rescue_transfer.finished : rescue_transfer.inspected;
}

namespace
{
// A request owns its queue until completion. Only final preflight may inspect it.
struct Request
{
    smp::ServingGate<smp::LockRank::block_request> gate;
    usize available{}, used{};

    template <class Probe>
    void during(Probe probe)
    {
        std::atomic<bool> started{}, done{};
        std::thread writer(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                CHECK(gate.enter());
                ++available;
                started.store(true, std::memory_order_relaxed);
                while (!done.load(std::memory_order_relaxed))
                {
                    std::this_thread::yield();
                }
                ++used;
                gate.leave();
            }
        );
        while (!started.load(std::memory_order_relaxed))
        {
            std::this_thread::yield();
        }
        probe();
        done = true;
        writer.join();
    }
};

Request block, rng;
smp::CpuId storage_cpu{}, extension_cpu{};
Status storage_status{};
bool storage_pending{};
usize storage_preflights{}, storage_seals{};
SystemPowerAction sealed_action{};
Kernel* boundary_kernel{};
Status boundary_status{};
SystemPowerAction boundary_action{};
std::jmp_buf boundary_escape;

void advance(Kernel& kernel)
{
    boundary_kernel = &kernel;
    if (setjmp(boundary_escape) == 0)
    {
        ok::detail::desktop_loop(false);
    }
}

// A distribution whose NIC retirement is qualified: it admits shutdown and
// stops its producers once. The kernel's own network owners stay the subject.
class NetworkExtension final : public KernelExtension
{
public:
    Status shutdown_storage_capability(fs::VirtualFileSystem&, SystemPowerAction) override;
    Status shutdown_storage_preflight(fs::VirtualFileSystem&, SystemPowerAction) override;
    Status shutdown_storage_seal(fs::VirtualFileSystem&, const ShutdownStorageBarrier&) override;

    static constexpr net::NativeUdpLink
        link{{2, 0x11, 0x22, 0x33, 0x44, 0x55}, {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}, {192, 0, 2, 2}, {192, 0, 2, 1}};

    Result<net::NativeUdpLink> network_link(Kernel&) override
    {
        ++links;
        return link;
    }

    Status network_try_transmit(Kernel&, std::span<const std::byte>) override
    {
        ++submissions;
        return transmit;
    }

    Result<net::NativeUdpTransmitState> network_poll_transmit(Kernel&, usize) override
    {
        ++reaps;
        if (release_credit)
        {
            transmit = {};
        }
        if (poll_failure != StatusCode::ok)
        {
            return Status{poll_failure, "hosted NIC failure"};
        }
        return net::NativeUdpTransmitState{0, 8};
    }

    Result<usize> network_receive(Kernel& kernel, std::span<std::byte>) override
    {
        ++receives;
        // The poller is active here: its own pass is never shutdown-qualified.
        if (probe_during_poll)
        {
            during_poll = kernel.shutdown_preflight_producers();
        }
        return Status::would_block();
    }

    usize tx_samples{}, busy_samples{}, owners{2}, reaps{}, receives{};
    bool tx_fault{};

    Status shutdown_transmit_idle(Kernel&, usize& pending) override
    {
        CHECK(native_shutdown_pending() && net::service_gate.owned_by_current_cpu());
        pending = ++tx_samples <= busy_samples ? owners : 0;
        if (tx_fault)
        {
            return Status::fault("TX ownership fault");
        }
        if (!pending && release_credit)
        {
            transmit = {};
        }
        return pending ? Status::would_block() : Status{};
    }

    Status shutdown_preflight(Kernel& kernel) override
    {
        CHECK(rng.available == rng.used);
        ++revalidations;
        return shutdown_capability(kernel);
    }

    Status shutdown_capability(Kernel&) override
    {
        CHECK(net::service_gate.owned_by_current_cpu());
        extension_cpu = smp::current_cpu();
        ++preflights;
        return capability;
    }

    Status shutdown_stop_producers(Kernel&) override
    {
        ++stops;
        return {};
    }

    usize links{}, submissions{}, preflights{}, revalidations{}, stops{};
    Status transmit{}, during_poll{}, capability{};
    StatusCode poll_failure{StatusCode::ok};
    bool probe_during_poll{}, release_credit{};
};

class LegacyExtension final : public KernelExtension
{
public:
    Status shutdown_preflight(Kernel&) override
    {
        return {};
    }

    Status shutdown_stop_producers(Kernel&) override
    {
        return {};
    }
};

static_assert(std::is_abstract_v<LegacyExtension>);
static_assert(!ShutdownExtension<LegacyExtension>);

struct MissingDrain : KernelExtension
{
    Status shutdown_storage_capability(fs::VirtualFileSystem&, SystemPowerAction) override;
    Status shutdown_storage_preflight(fs::VirtualFileSystem&, SystemPowerAction) override;
    Status shutdown_storage_seal(fs::VirtualFileSystem&, const ShutdownStorageBarrier&) override;
    Status shutdown_capability(Kernel&) override;
    Status shutdown_preflight(Kernel&) override;
    Status shutdown_stop_producers(Kernel&) override;
};

struct HiddenDrain : MissingDrain
{
    using MissingDrain::shutdown_transmit_idle;
    Status shutdown_transmit_idle(const Kernel&);
};

static_assert(!ShutdownExtension<MissingDrain> && !ShutdownExtension<HiddenDrain>);
static_assert(ShutdownExtension<NetworkExtension>);
NetworkExtension network;

bool entropy_called{};

void setup(Kernel& kernel, KernelExtension* extension, bool named)
{
    KernelConfig config{};
    config.extension = extension;
    CHECK(kernel.boot(config));
    if (named)
    {
        CHECK(!native::shared_files.ready() && native::start_boot_services(kernel));
        CHECK(entropy_called && native::check_runtime_objects());
    }
    else
    {
        CHECK(native::activate_pool());
        CHECK(native::shared_files.bind(native::page_pool));
        CHECK(kernel.scheduler().set_shared_memory_files(native::shared_files));
    }
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    auto made = kernel.scheduler().create_init_process(
        kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 4096})
    );
    CHECK(made && made.value() == 1);
    auto& process = *kernel.scheduler().find(1);
    process.set_credentials(user::root_credentials());
    process.resources().native_space = {0x100000, 0, 1};
    CHECK(native::allocate(process.resources().native_pages, hw::user_begin, hw::page_read | hw::page_execute));
    auto& thread = process.leader();
    CHECK(native::prepare_native_thread(thread));
    thread.native_active = true;
    CHECK(native::private_signal_process(kernel, 1));
    CHECK(native::private_signal_queue(thread));
    CHECK(kernel.scheduler().set_runnable(1));
    CHECK(kernel.scheduler().activate_thread(1, thread.tid));
    CHECK(kernel.posix().activate(1));
    native::runtime_kernel = &kernel;
    native::started = true;
    native::original_shutdown_owner = {&native::original_shutdown_owner, 1, 1, thread.tid};
    mock::shutdown_backend_owners = 1;
}

i64 invoke(Kernel& kernel, syscall::Number number, uptr value, usize reserved = 0)
{
    hw::Syscall call{static_cast<uptr>(number), {value, 0, 0, 0, 0, 0}};
    if (reserved)
    {
        call.arguments[reserved] = 1;
    }
    bool complete = true;
    const auto result = native::dispatch(kernel, kernel.scheduler().current_pid(), call, complete);
    CHECK(complete);
    return result;
}

i64 prepare(Kernel& kernel, uptr action = OK_POWER_HALT)
{
    return invoke(kernel, syscall::Number::power_prepare, action);
}

i64 commit(Kernel& kernel, uptr token = 1)
{
    return invoke(kernel, syscall::Number::power_commit, token);
}

void unchanged(Kernel& kernel, usize preflights)
{
    const auto report = native::shutdown_report(kernel);
    CHECK(!native_shutdown_pending() && !native::shutdown_admission_closed);
    CHECK(!report.retirement_started && report.native_threads == 1 && report.address_spaces == 1);
    CHECK(report.leased_entries == 1 && mock::shutdown_backend_owners == 1);
    CHECK(storage_preflights == preflights && !storage_seals && !mock::entries && !mock::copies && !mock::outputs);
}

void module_shutdown(Kernel& kernel, std::string_view mode)
{
    using Owner = HostedModuleInventory;
    auto& loader = native_module_loader();
    Owner::seed(mode);
    CHECK(!loader.shutdown_stop());
    if (mode == "module-defunct" || mode == "module-unknown")
    {
        CHECK(prepare(kernel) == -95 && commit(kernel) == -22);
        unchanged(kernel, 0);
        CHECK(!Owner::resets && !Owner::stops && !Owner::capabilities);
    }
    else
    {
        CHECK(prepare(kernel) == 1 && Owner::capabilities == 1 && !Owner::preflights && !Owner::resets);
        CHECK(commit(kernel) == 0 && !Owner::resets);
        advance(kernel);
        CHECK(Owner::preflights == 1 && Owner::stops == 1 && Owner::resets == 1);
        CHECK(!loader.shutdown_stop() && !loader.unload("sound"));
        if (!Owner::fail_reset)
        {
            CHECK(boundary_status && boundary_action == SystemPowerAction::halt && storage_seals == 1);
            CHECK(!Owner::dma.cpu && loader.module_memory().clean(0));
            return;
        }
        CHECK(!boundary_status && boundary_action == SystemPowerAction::halt);
        // A stuck output costs the clean verdict, not the files.
        CHECK(boundary_status.code() == StatusCode::io_error && storage_seals == Owner::attached);
    }
    const auto retained = loader.info("sound");
    CHECK(retained && retained.value().memory.pages == 16 && loader.module_count() == 1);
    CHECK(Owner::dma.cpu && loader.module_memory().page_references(Owner::dma.head).value() == 1);
}

void wire(Kernel& kernel)
{
    CHECK(commit(kernel) == -22); // No public reservation, even for original PID1.
    for (const auto number : {syscall::Number::power_prepare, syscall::Number::power_commit})
    {
        CHECK(invoke(kernel, number, 0) == -22);
        CHECK(invoke(kernel, number, OK_POWER_TOKEN_MAX + uptr{1}) == -22);
        for (usize index = 1; index < 6; ++index)
        {
            CHECK(invoke(kernel, number, 1, index) == -22);
        }
        if constexpr (sizeof(uptr) == 8)
        {
            CHECK(invoke(kernel, number, static_cast<uptr>(u64{1} << 32) | 1) == -22);
        }
    }
    CHECK(prepare(kernel, 4) == -22);
    CHECK(prepare(kernel, OK_POWER_REBOOT) == -95);
    CHECK(prepare(kernel, OK_POWER_POWEROFF) == -95);
    auto& process = *kernel.scheduler().find(1);
    process.resources().personality = sched::UserPersonality::linux;
    CHECK(prepare(kernel) == -38 && commit(kernel) == -38);
    process.resources().personality = sched::UserPersonality::native;
    unchanged(kernel, 0);
}

void credentials(Kernel& kernel, usize expected_preflights, uptr action = OK_POWER_HALT)
{
    auto& process = *kernel.scheduler().find(1);
    for (unsigned index = 0; index < 7; ++index)
    {
        auto ids = user::root_credentials();
        if (index == 0)
        {
            ids.uid = 1;
        }
        if (index == 1)
        {
            ids.euid = 1;
        }
        if (index == 2)
        {
            ids.suid = 1;
        }
        if (index == 3)
        {
            ids.gid = 1;
        }
        if (index == 4)
        {
            ids.egid = 1;
        }
        if (index == 5)
        {
            ids.sgid = 1;
        }
        if (index == 6)
        {
            ids.kernel_space = true;
        }
        process.set_credentials(ids);
        CHECK(prepare(kernel, action) == -1 && commit(kernel) == -1);
        // Identity is checked even on a malformed native request.
        CHECK(invoke(kernel, syscall::Number::power_commit, 0, 5) == -1);
    }
    process.set_credentials(user::root_credentials());
    process.set_parent(7);
    CHECK(prepare(kernel, action) == -1 && commit(kernel) == -1);
    process.set_parent(0);
    auto peer = kernel.scheduler().create_thread(1, process.leader().context);
    CHECK(peer);
    CHECK(prepare(kernel, action) == -1 && commit(kernel) == -1);
    CHECK(kernel.scheduler().set_runnable(1));
    CHECK(kernel.scheduler().activate_thread(1, peer.value()));
    CHECK(prepare(kernel, action) == -1 && commit(kernel) == -1);
    CHECK(kernel.scheduler().exit_thread(1, peer.value(), 0));
    CHECK(kernel.scheduler().activate_thread(1, process.leader().tid));
    unchanged(kernel, expected_preflights);
}

void policy(Kernel& kernel)
{
    credentials(kernel, 0);
    auto* process = kernel.scheduler().find(1);
    const auto leader = process->leader().tid;
    auto made = kernel.scheduler().create_user_process("service", process->leader().context);
    CHECK(made);
    const auto child = made.value();
    auto* service = kernel.scheduler().find(child);
    service->set_parent(1);
    CHECK(kernel.scheduler().find(1)->add_child(child));
    service->set_credentials(user::root_credentials());
    CHECK(kernel.scheduler().set_runnable(child));
    CHECK(kernel.scheduler().activate_thread(child, service->leader().tid));
    CHECK(prepare(kernel) == -1 && commit(kernel) == -1); // Root child is not original init.
    CHECK(kernel.scheduler().activate_thread(1, leader));
    CHECK(prepare(kernel) == 1); // Reservation precedes retirement of a live service.
    CHECK(storage_preflights == 1 && prepare(kernel) == 1 && storage_preflights == 1);
    CHECK(prepare(kernel, OK_POWER_REBOOT) == -16);
    CHECK(commit(kernel, 2) == -22 && commit(kernel) == -16);
    ++native::original_shutdown_owner.incarnation;
    CHECK(prepare(kernel) == -1 && commit(kernel) == -1);
    --native::original_shutdown_owner.incarnation;
    credentials(kernel, 1);
    CHECK(kernel.scheduler().exit_process(child, 0));
    CHECK(commit(kernel) == -16); // A zombie is still an unreaped original-init child.
    CHECK(kernel.scheduler().wait_process(1, child));
    CHECK(kernel.scheduler().find(1)->children().empty());
    CHECK(commit(kernel) == 0 && native_shutdown_pending());
    const auto report = native::shutdown_report(kernel);
    CHECK(!report.retirement_started && report.address_spaces == 1 && report.leased_entries == 1);
    CHECK(!storage_seals && !native::shutdown_admission_closed);
}

void preflight(Kernel& kernel)
{
    usize passes{};
    fs::set_storage_housekeeping(
        [](void* context, u64)
        {
            ++*static_cast<usize*>(context);
            return Status{};
        },
        &passes
    );
    for (const auto status :
         {Status::unsupported("hosted inventory refusal"),
          Status::busy("hosted preflight refusal"),
          Status::io_error("hosted invariant refusal")})
    {
        storage_status = status;
        const auto expected = status.code() == StatusCode::unsupported ? -95
                              : status.code() == StatusCode::busy      ? -16
                                                                       : -5;
        CHECK(prepare(kernel) == expected);
        CHECK(commit(kernel) == -22);
        unchanged(kernel, storage_preflights);
        CHECK(fs::run_storage_housekeeping(storage_preflights * fs::storage_housekeeping_interval_ns));
        CHECK(passes == storage_preflights);
    }
    storage_status = {};
    block.during([&] { CHECK(prepare(kernel) == 1); });
    CHECK(storage_preflights == 4);
    CHECK(!native_shutdown_pending());
    fs::set_storage_housekeeping(nullptr, nullptr);
}

void periodic_shutdown(Kernel& kernel, std::string_view mode, display::Seat* retiring = nullptr)
{
    const bool stalled = mode == "periodic-timeout";
    Status completion = stalled                      ? Status::io_error("periodic request timed out")
                        : mode == "periodic-failure" ? Status::io_error("periodic flush failed")
                                                     : Status{};
    fs::set_storage_housekeeping(
        [](void* context, u64)
        {
            auto* ticket = fs::SyncScope::take(nullptr);
            CHECK(ticket && !storage_pending);
            storage_pending = true;
            ticket->mount = context;
            ticket->advance = [](void* mount, u64, fs::SyncTicket* next)
            {
                // To the end in one call: the driver, not the kernel, gives up.
                CHECK(next && next->draining && native::steps_closed.load() && storage_pending);
                const auto status = *static_cast<Status*>(mount);
                storage_pending = status.message() == "periodic request timed out";
                return status;
            };
            return Status::would_block();
        },
        &completion
    );
    CHECK(prepare(kernel) == 1 && commit(kernel, 2) == -22);
    CHECK(fs::run_storage_housekeeping(1) && storage_pending);
    if (retiring)
    {
        CHECK(commit(kernel) == -16 && !native_shutdown_pending());
        CHECK(storage_pending && kernel.transmit_backlog().pending == 1 && !network.tx_samples);
        CHECK(!retiring->service(2) && !retiring->retirement_pending());
    }
    CHECK(commit(kernel) == 0 && storage_pending);
    advance(kernel);
    CHECK(storage_pending == stalled);
    if (!completion)
    {
        CHECK(boundary_status.code() == StatusCode::io_error);
        CHECK(boundary_status.message() == completion.message());
        CHECK(storage_preflights == 1 && !storage_seals && boundary_action == SystemPowerAction::halt);
        CHECK(native_shutdown_loss().stages && native_shutdown_abandoned());
    }
    else
    {
        CHECK(boundary_status && boundary_action == SystemPowerAction::halt);
        CHECK(storage_preflights == 2 && storage_seals == 1);
    }
    completion = {};
    CHECK(fs::run_storage_housekeeping(1 + fs::storage_housekeeping_interval_ns) && storage_pending == stalled);
    fs::set_storage_housekeeping(nullptr, nullptr);
    CHECK(storage_pending == stalled);
}

usize irq_calls{};

void queue_irq()
{
    CHECK(interrupt::start_platform_irqs());
    CHECK(
        interrupt::bind_platform_irq(
            3,
            interrupt::IrqTrigger::level,
            [](void*, interrupt::IrqLine) { ++irq_calls; },
            nullptr
        )
    );
    ok_interrupt_top_half(3);
    CHECK(interrupt::platform_irq_pending());
}

void pending(Kernel& kernel)
{
    CHECK(prepare(kernel) == 1);
    auto& thread = kernel.scheduler().find(1)->leader();
    CHECK(kernel.scheduler().configure_cpus(2) && kernel.scheduler().set_online_cpus(3));
    CHECK(kernel.scheduler().activate_thread(1, thread.tid));
    thread.syscall_pending = true;
    thread.native_frame.registers[14] = OK_SYS_POWER_COMMIT;
    thread.native_frame.registers[9] = 1;
    smp::return_work[0].begin();
    // CPU 1 samples time after admission. CPU 0 commits and requeues init before the pick.
    mock::clock_hook = []
    {
        CHECK(smp::current_cpu() == 1 && native::runtime_step_active[1]);
        const smp::ScopedHostedCpu boot{0};
        CHECK(!native::step(*native::runtime_kernel) && native_shutdown_pending());
    };
    {
        const smp::ScopedHostedCpu remote{1};
        CHECK(!native::step(kernel));
        CHECK(smp::evidence_cpus[1].steals.load() == 1);
        CHECK(!kernel.scheduler().cpu_slot(1).occupied() && !mock::entries);
    }
    CHECK(smp::return_work[0].pending());
    CHECK(!thread.syscall_pending && thread.native_frame.registers[0] == 0);
    CHECK(native_shutdown_pending() && !native::any_step_active());
    queue_irq();
    native::secondary_admission.store(true);
    {
        const smp::ScopedHostedCpu remote{1};
        CHECK(!ok_smp_secondary_step(1));
        CHECK(!irq_calls);
    }
    CHECK(native::shutdown_outer_boundary(kernel));
    // The boundary's wait for other CPUs' steps closed them (spec 1.4): a step
    // publishes itself active and then sees the close, so none can start
    // after the wait looked; the refused step leaves no active flag.
    CHECK(native::steps_closed.load());
    // CPU 1 passed its first check, then published only after the scan.
    {
        const smp::ScopedHostedCpu remote{1};
        const native::RuntimeStepGuard late;
        CHECK(native::steps_closed.load() && native::runtime_step_active[1]);
        const smp::ScopedHostedCpu boot{0};
        mock::clock_fail = true; // A second drain cannot make progress here.
        CHECK(native::shutdown_outer_boundary(kernel));
        mock::clock_fail = false;
        CHECK(!native::shutdown_report(kernel).step_active);
        const native::RuntimeStepGuard local;
        CHECK(!native::shutdown_outer_boundary(kernel));
    }
    const auto before = native::shutdown_report(kernel);
    CHECK(!before.retirement_started && before.address_spaces == 1 && before.leased_entries == 1);
    CHECK(!native::shutdown_admission_closed && !storage_seals && !mock::entries);
    CHECK(!native::step(kernel) && !mock::entries && !native::any_step_active());
    // The hosted backend cannot park an online secondary.
    smp::detail::online.store(3);
    advance(kernel);
    CHECK(!boundary_status && boundary_action == SystemPowerAction::halt);
    CHECK(!native::shutdown_report(kernel).retirement_started && !storage_seals);
}

void console(Kernel& kernel)
{
    CHECK(kernel.scheduler().shutdown_console_status());
    auto* init = kernel.scheduler().find(1);
    auto made = kernel.scheduler().create_user_process("leased-service", init->leader().context);
    CHECK(made);
    const auto child = made.value();
    kernel.scheduler().find(child)->set_parent(1);
    CHECK(kernel.scheduler().find(1)->add_child(child));
    auto epoch = kernel.scheduler().claim_console(child);
    CHECK(epoch);
    CHECK(!kernel.scheduler().shutdown_console_status());
    kernel.scheduler().console_input('s');
    CHECK(kernel.scheduler().console_readable(child, epoch.value()));
    CHECK(!kernel.scheduler().shutdown_console_status());
    mock::shutdown_backend_executing = true;
    CHECK(prepare(kernel) == 1); // PREPARE must precede service and console retirement.
    CHECK(commit(kernel) == -16);
    CHECK(kernel.scheduler().revoke_console(epoch.value()));
    CHECK(kernel.scheduler().shutdown_console_status());
    CHECK(!kernel.scheduler().console_readable(child, epoch.value()));
    kernel.scheduler().console_input('x'); // Closed admission to this lease drops input.
    CHECK(kernel.scheduler().shutdown_console_status());
    CHECK(commit(kernel) == -16); // Console retirement does not replace child reap.
    CHECK(kernel.scheduler().exit_process(child, 0));
    CHECK(kernel.scheduler().wait_process(1, child));
    CHECK(commit(kernel) == -16 && !native_shutdown_pending());
    mock::shutdown_backend_executing = false;
    CHECK(kernel.scheduler().shutdown_console_status());
    CHECK(commit(kernel) == 0 && native_shutdown_pending() && !storage_seals);
}

void control_references(Kernel& kernel)
{
    const auto violations = smp::lock_violation_count(0);
    CHECK(kernel.scheduler().shutdown_endpoint_status());
    CHECK(smp::lock_violation_count(0) == violations);
    auto opened = kernel.posix().unix_socket(posix::o_NONBLOCK);
    CHECK(opened);
    const auto listener = opened.value();
    CHECK(kernel.scheduler().shutdown_endpoint_status().code() == StatusCode::busy);
    auto& resources = kernel.scheduler().find(1)->resources();
    const auto listener_id = resources.files.entry(listener)->description;
    CHECK(kernel.posix().bind_unix_description(listener_id, "/tmp/native-power-control.sock"));
    CHECK(kernel.posix().listen_unix_description(listener_id, 4));
    CHECK(kernel.vfs().socket_path_reference_count() == 1 && kernel.scheduler().unix_endpoint_count() == 1);
    auto duplicate = kernel.posix().duplicate(listener);
    CHECK(duplicate);
    auto client = kernel.posix().unix_socket(posix::o_NONBLOCK);
    CHECK(client);
    auto connected = kernel.posix().connect_unix_description(
        resources.files.entry(client.value())->description,
        "/tmp/native-power-control.sock"
    );
    CHECK(connected && connected.value());
    CHECK(kernel.scheduler().unix_endpoint_count() == 3);
    CHECK(prepare(kernel) == 1); // Valid endpoint owners are still live during reservation.
    CHECK(commit(kernel) == -16);
    auto accepted = kernel.posix().prepare_unix_accept(listener_id, posix::o_NONBLOCK);
    CHECK(accepted);
    CHECK(!kernel.scheduler().shutdown_endpoint_status() && commit(kernel) == -16);
    CHECK(kernel.posix().close(listener));
    CHECK(kernel.vfs().socket_path_reference_count() == 1 && kernel.scheduler().unix_endpoint_count() == 3);
    CHECK(kernel.posix().close(duplicate.value()));
    CHECK(kernel.vfs().socket_path_reference_count() == 1 && kernel.scheduler().unix_endpoint_count() == 3);
    CHECK(kernel.posix().close(client.value()));
    CHECK(!kernel.scheduler().shutdown_endpoint_status() && commit(kernel) == -16);
    accepted.value().cancel();
    CHECK(kernel.scheduler().unix_endpoint_count() == 0 && !kernel.vfs().socket_path_reference_count());
    CHECK(kernel.scheduler().shutdown_endpoint_status());
    auto retained = kernel.vfs().resolve_socket({}, "/tmp/native-power-control.sock");
    CHECK(retained);
    CHECK(kernel.vfs().socket_path_reference_count() == 1 && commit(kernel) == -16);
    CHECK(retained.value().release());
    // Closing the final OFD releases the binding and pending queue. A linked
    // socket filename remains harmless and does not require unlink policy.
    auto linked = kernel.vfs().resolve({}, "/tmp/native-power-control.sock");
    CHECK(linked);
    CHECK(linked.value().node()->metadata().type == fs::NodeType::socket);
    CHECK(linked.value().release());
    CHECK(commit(kernel) == 0 && native_shutdown_pending() && !storage_seals);
}

void reservations(Kernel& kernel)
{
    auto operation = kernel.scheduler().prepare_descriptor(1);
    CHECK(operation);
    CHECK(!kernel.scheduler().shutdown_endpoint_status());
    CHECK(!kernel.scheduler().unix_endpoint_count() && !kernel.vfs().socket_path_reference_count());
    CHECK(prepare(kernel) == 1 && commit(kernel) == -16);
    unchanged(kernel, 1);
    CHECK(operation.value().cancel());
    CHECK(kernel.scheduler().shutdown_endpoint_status());
    CHECK(commit(kernel) == 0 && native_shutdown_pending() && !storage_seals);
}

void clean_action(Kernel& kernel, u32 action)
{
    arch::hosted_power::reboot_enabled = true;
    credentials(kernel, 0, action);
    const auto selected = action == OK_POWER_REBOOT ? SystemPowerAction::reboot : SystemPowerAction::halt;
    const auto other = action == OK_POWER_REBOOT ? OK_POWER_HALT : OK_POWER_REBOOT;
    CHECK(prepare(kernel, action) == 1);
    CHECK(storage_preflights == 1 && arch::hosted_power::preflights == 1);
    CHECK(prepare(kernel, action) == 1 && prepare(kernel, other) == -16);
    CHECK(storage_preflights == 1 && arch::hosted_power::preflights == 1);
    CHECK(commit(kernel) == 0 && native_shutdown_pending() && !storage_seals);
    queue_irq();
    advance(kernel);
    CHECK(boundary_status && boundary_action == selected);
    CHECK(!interrupt::platform_irqs_started() && !interrupt::start_platform_irqs());
    CHECK(!interrupt::drain_platform_irqs() && !irq_calls);
    CHECK(storage_preflights == 2 && storage_seals == 1 && sealed_action == selected);
    CHECK(arch::hosted_power::preflights == 2 && arch::hosted_power::interrupt_closures == 1);
    CHECK(native::shutdown_report(kernel).retirement_completed && !mock::entries);
}

void reboot_preflight(Kernel& kernel)
{
    arch::hosted_power::reboot_enabled = true;
    arch::hosted_power::reboot_status = Status::busy("controller busy");
    CHECK(prepare(kernel, OK_POWER_REBOOT) == -16 && commit(kernel) == -22);
    unchanged(kernel, 0);
    arch::hosted_power::reboot_status = Status::unsupported("controller absent");
    CHECK(prepare(kernel, OK_POWER_REBOOT) == -95 && commit(kernel) == -22);
    unchanged(kernel, 0);
    arch::hosted_power::reboot_status = {};
    CHECK(prepare(kernel, OK_POWER_REBOOT) == 1 && commit(kernel) == 0);
    arch::hosted_power::reboot_status = Status::busy("controller changed after reservation");
    advance(kernel);
    CHECK(boundary_status.code() == StatusCode::busy && boundary_action == SystemPowerAction::reboot);
    CHECK(native_shutdown_pending() && !storage_seals && storage_preflights == 1);
    CHECK(!arch::hosted_power::interrupt_closures && !native::shutdown_report(kernel).retirement_started);
    const auto before = arch::hosted_power::preflights;
    advance(kernel);
    CHECK(!boundary_status && boundary_action == SystemPowerAction::none && arch::hosted_power::preflights == before);
}

i64 call(Kernel& kernel, syscall::Number number, std::array<uptr, 6> arguments)
{
    hw::Syscall request{static_cast<uptr>(number), arguments};
    bool complete = true;
    const auto result = native::dispatch(kernel, kernel.scheduler().current_pid(), request, complete);
    CHECK(complete);
    return result;
}

// Leave the file linked and mapped through halt. The mount owns the last reference.
void named_memory(Kernel& kernel)
{
    mock::spaces_enabled = true;
    CHECK(kernel.vfs().shm_mounted());
    const auto file = kernel.posix().open("/dev/shm/halt", posix::o_CREAT | posix::o_RDWR, 0600);
    CHECK(file && kernel.posix().ftruncate(file.value(), 8192));
    const auto address =
        call(kernel, syscall::Number::mmap, {0, 8192, 3, posix::map_SHARED, static_cast<uptr>(file.value()), 0});
    CHECK(address > 0 && native::shared_files.ledger().aliases == 2);
    const auto child = call(kernel, syscall::Number::fork, {});
    CHECK(child > 1 && native::shared_files.ledger().aliases == 4);
    ++mock::shutdown_backend_owners;

    auto& parent = *kernel.scheduler().find(1);
    auto& waiter = *kernel.scheduler().find(child);
    const uptr word = address + 4096;
    auto request = native::FutexRequest{native::FutexOperation::wait, word};
    request.domain = native::FutexKeyDomain::anonymous_shared_operation;
    bool complete = true;
    CHECK(kernel.scheduler().activate_thread(child, waiter.leader().tid));
    waiter.leader().syscall_pending = true;
    CHECK(native::futex(kernel, child, request, complete) == 0 && !complete);
    CHECK(native::page_pool.pinned_count() == 1);
    CHECK(kernel.scheduler().activate_thread(1, parent.leader().tid));
    CHECK(kernel.posix().ftruncate(file.value(), 4096).code() == StatusCode::busy);
    request.operation = native::FutexOperation::wake;
    request.value = 1;
    complete = true;
    CHECK(native::futex(kernel, 1, request, complete) == 1 && complete);
    CHECK(kernel.scheduler().activate_thread(child, waiter.leader().tid));
    CHECK(native::resume_futex(kernel, waiter, waiter.leader(), native::futex_object(child, waiter.leader().tid)) == 0);
    waiter.leader().syscall_pending = false;
    CHECK(kernel.scheduler().activate_thread(1, parent.leader().tid));
    CHECK(!native::page_pool.pinned_count());
    CHECK(kernel.posix().ftruncate(file.value(), 4096));
    CHECK(native::shared_files.ledger().aliases == 2);
    for (auto pid : {i64{1}, child})
    {
        auto& resources = kernel.scheduler().find(pid)->resources();
        CHECK(native::resolve_shm_fault(resources, address + 4096) == native::ModuleFaultResult::bus_error);
    }
    CHECK(native::futex(kernel, 1, request, complete) == -14);
    CHECK(kernel.posix().ftruncate(file.value(), 8192));
    CHECK(native::futex(kernel, 1, request, complete) == 0);
    CHECK(native::shared_files.ledger().aliases == 3);

    // The display ioctl's first copy must restore a regrown argument.
    ok_seat_lease lease{sizeof(lease), OK_SEAT_UAPI_VERSION, 0, 0, 0};
    CHECK(kernel.posix().pwrite(file.value(), std::as_bytes(std::span{&lease, 1}), 4096).value() == sizeof(lease));
    CHECK(native::seat_control(kernel, waiter, OK_SEAT_IOC_ACQUIRE, word) == 0);
    CHECK(
        kernel.posix().pread(file.value(), std::as_writable_bytes(std::span{&lease, 1}), 4096).value() == sizeof(lease)
    );
    CHECK(lease.generation && native::seat_control(kernel, waiter, OK_SEAT_IOC_RELEASE, 0) == 0);
    CHECK(kernel.posix().ftruncate(file.value(), 4096) && kernel.posix().ftruncate(file.value(), 8192));
    CHECK(native::store_display(parent.resources().native_space, word, lease));

    const uptr first = static_cast<uptr>(address);
    CHECK(kernel.posix().ftruncate(file.value(), 0) && kernel.posix().ftruncate(file.value(), 8192));
    CHECK(native::futex_wake_operation(kernel, 1, {first, word, 1, 1, 0, false, request.domain}) == 0);
    CHECK(kernel.posix().ftruncate(file.value(), 0) && kernel.posix().ftruncate(file.value(), 8192));
    CHECK(native::futex_requeue(kernel, 1, {first, word, 1, 1, 0, true, false, request.domain}) == 0);
    CHECK(kernel.posix().ftruncate(file.value(), 4096));
    native::finish(kernel, child, 0);
    CHECK(kernel.posix().wait(1, child));
    CHECK(native::shared_files.ledger().aliases == 1);
    mock::copies = mock::outputs = 0;
    CHECK(kernel.posix().close(file.value()));
}

i32 udp_socket(Kernel& kernel);

// A backend that refuses a PC without an executable translation, as the SMP
// backends do; the others return other codes.
StatusCode entry_refusal{StatusCode::not_found};
bool restore_refused{};

Result<hw::Trap> refusing_entry(
    hw::AddressSpace& space,
    hw::UserFrame& frame,
    const hw::KernelEntryStackView& view,
    memory::KernelEntryStackHandle,
    u64,
    u64
)
{
    auto& resources = native::space_owner(space)->resources();
    for (const auto& page : resources.native_pages)
    {
        if (frame.pc - page.virtual_address < hw::page_size && (page.flags & hw::page_execute))
        {
            return hw::enter_owned(space, frame, view);
        }
    }
    if (restore_refused)
    {
        CHECK(native::resolve_shm_fault(resources, frame.pc) == native::ModuleFaultResult::resolved);
    }
    return Status{entry_refusal, "no executable translation"};
}

// The other CPU of a race: it owns the process's mm and shm_gate, lets the
// caller reach mm, revokes the page as a shrink does, and rolls back once the
// caller waits for the shrink (or gave up).
template <class Operation>
i64 across_rollback(sched::ProcessResources& resources, u16 slot, Operation operation)
{
    std::atomic<bool> holds{}, done{};
    const auto& spins = smp::cpu_modes[0].spins;
    const auto before = spins.load();
    std::thread peer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            const native::ShmGate::Guard gate(native::shm_gate);
            native::ShmRevocation change{};
            {
                const sched::AddressSpaceGate::Hold hold(resources.mm);
                holds = true;
                while (spins.load() == before)
                {
                    std::this_thread::yield();
                }
                CHECK(native::revoke_shm(resources, slot, 1, change) && change.saved);
            }
            while (spins.load() < before + 2 && !done)
            {
                std::this_thread::yield();
            }
            {
                const sched::AddressSpaceGate::Hold hold(resources.mm);
                change.rollback(resources);
            }
            change.finish();
        }
    );
    while (!holds)
    {
        std::this_thread::yield();
    }
    const i64 result = operation();
    done = true;
    peer.join();
    return result;
}

void i386_register(hw::UserFrame& frame, usize index, u64 value)
{
    constexpr usize map[]{7, 6, 5, 4, 0, 2, 1, 0};
    frame.registers[map[index]] = value;
}

// Whether TCP owns a legacy socketcall after the capture of its trap.
bool tcp_socketcall(Kernel& kernel, sched::ProcessControlBlock& process, u32 selector, uptr words)
{
    using C = lu::Codec<lu::Profile::i386>;
    static native::SyscallOriginTable<lu::Profile::i386> origins{native::entry_stacks};
    static native::VfsStatContinuation<lu::Profile::i386> vfs{native::entry_stacks};
    static native::SharedNativeCapture<lu::Profile::i386> capture{native::entry_stacks};
    auto& thread = process.leader();
    CHECK(origins.prepare(thread) && vfs.prepare(thread));
    CHECK(kernel.scheduler().activate_thread(process.pid(), thread.tid));
    const auto saved = thread.native_frame;
    thread.native_frame = {};
    thread.native_frame.pc = hw::user_begin + 2;
    thread.native_frame.sp = hw::user_begin + 4096;
    i386_register(thread.native_frame, C::profile.number_register, 102);
    i386_register(thread.native_frame, C::profile.argument_registers[0], selector);
    i386_register(thread.native_frame, C::profile.argument_registers[1], words);
    const auto view = native::entry_stacks.activate_entry(thread.entry_stack, {process.pid(), thread.tid}, 0);
    CHECK(view);
    const auto trap = std::exchange(mock::entry_trap, hw::Trap{hw::TrapKind::syscall, 128});
    CHECK(capture.enter(origins, vfs, process, thread, view.value(), kernel.scheduler()));
    mock::entry_trap = trap;
    CHECK(!process.resources().mm.held());
    CHECK(native::entry_stacks.deactivate_entry(thread.entry_stack, {process.pid(), thread.tid}, 0));
    const bool owned = origins.has_tcp_immediate(thread);
    origins.retire(thread);
    thread.native_frame = saved;
    return owned;
}

// Every way to a page that a truncation revoked: it comes back after the file
// regrew or the shrink rolled back, and past the end the access fails.
void revoked_pages(Kernel& kernel)
{
    using Fault = native::ModuleFaultResult;
    constexpr usize page = hw::page_size;
    mock::spaces_enabled = true;
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(1);
    auto& resources = process.resources();
    const auto file = kernel.posix().open("/dev/shm/revoked", posix::o_CREAT | posix::o_RDWR, 0600).value();
    const auto size = [&](usize pages)
    {
        CHECK(kernel.posix().activate(1) && scheduler.activate_thread(1, process.leader().tid));
        CHECK(kernel.posix().ftruncate(file, pages * page));
    };
    const auto map = [&](uptr protection)
    {
        const auto address = call(
            kernel,
            syscall::Number::mmap,
            {0, 3 * page, protection, posix::map_SHARED, static_cast<uptr>(file), 0}
        );
        CHECK(address > 0);
        return static_cast<uptr>(address);
    };
    size(3);
    const uptr data = map(3), word = data + page;
    // Only Linux programs map a file with execute permission.
    resources.personality = sched::UserPersonality::linux;
    const uptr code = map(5);
    resources.personality = sched::UserPersonality::native;
    const auto present = [&](uptr address) { return hw::user_range(resources.native_space, address, 4, false); };
    const auto cycle = [&]
    {
        size(1);
        size(3);
        CHECK(!present(word));
    };

    // A handler or restorer in a revoked page keeps the access of its mapping.
    size(1);
    CHECK(native::executable_address(resources, code + page) && !native::executable_address(resources, word));
    hw::UserFrame handler{};
    handler.pc = code + page;
    handler.sp = data + 64;
    CHECK(native::private_signal_can_enter(process, handler));
    handler.pc = word;
    CHECK(!native::private_signal_can_enter(process, handler));
    size(3);

    // An access resolves what it reaches before the first hole, whatever its size.
    cycle();
    CHECK(call(kernel, syscall::Number::munmap, {word, page}) == 0);
    const auto everything = hw::user_end - data;
    CHECK(
        native::resolve_user_access(resources.native_space, data, everything, false, nullptr).code()
        == StatusCode::not_found
    );
    CHECK(!present(data + 2 * page));
    CHECK(native::resolve_user_access(resources.native_space, data + 2 * page, everything / 2, false, nullptr));
    CHECK(present(data + 2 * page));
    CHECK(
        call(
            kernel,
            syscall::Number::mmap,
            {word, page, 3, posix::map_SHARED | posix::map_FIXED, static_cast<uptr>(file), page}
        )
        == static_cast<i64>(word)
    );
    cycle();
    CHECK(native::resolve_user_access(resources.native_space, data, 3 * page, false, nullptr));
    CHECK(present(word) && present(data + 2 * page));

    // Words that a concurrent shrink takes away until it rolls back.
    const auto slot = resources.native_pages.view().find(word)->shm_slot;
    const auto domain = native::FutexKeyDomain::anonymous_shared_operation;
    CHECK(
        across_rollback(
            resources,
            slot,
            [&] { return native::futex_wake_operation(kernel, 1, {data, word, 1, 1, 0, false, domain}); }
        )
        == 0
    );
    CHECK(
        across_rollback(
            resources,
            slot,
            [&] { return native::futex_requeue(kernel, 1, {word, data, 1, 1, 0, true, false, domain}); }
        )
        == 0
    );
    native::RobustUserAccess robust{kernel, process};
    CHECK(across_rollback(resources, slot, [&] { return robust.load32(word) ? 0 : -14; }) == 0);
    CHECK(across_rollback(resources, slot, [&] { return robust.compare_exchange32(word, 0, 5) ? 0 : -14; }) == 0);
    CHECK(robust.load32(word).value() == 5);
    auto request = native::FutexRequest{native::FutexOperation::wake, word};
    request.domain = domain;
    CHECK(
        across_rollback(
            resources,
            slot,
            [&]
            {
                bool complete = true;
                return native::futex(kernel, 1, request, complete);
            }
        )
        == 0
    );
    CHECK(native::runtime_failure && !native::quarantine_live.load());

    // An interface request whose record lies in a page that came back.
    const auto udp = udp_socket(kernel);
    std::array<u8, 40> record{'e', 't', 'h', '0'};
    cycle();
    CHECK(kernel.posix().pwrite(file, std::as_bytes(std::span{record}), page).value() == record.size());
    hw::UserFrame frame{};
    frame.registers[14] = 16; // ioctl
    frame.registers[9] = static_cast<uptr>(udp);
    frame.registers[10] = 0x8915; // SIOCGIFADDR
    frame.registers[11] = word;
    bool complete = true;
    const auto refuse = [](hw::Syscall, bool&) -> i64 { return -38; };
    CHECK(user::linux_bootstrap::dispatch<lu::Profile::x86_64>(kernel, 1, frame, complete, refuse) == 0 && complete);
    CHECK(kernel.posix().pread(file, std::as_writable_bytes(std::span{record}), page).value() == record.size());
    CHECK(record[16] == 2 && record[20] == 192);

    // The descriptor of a socketcall, peeked at with and without siblings.
    CHECK(kernel.activate_native_tcp());
    const auto stream = kernel.native_tcp_operations().open(1);
    CHECK(stream);
    const std::array<u32, 2> words{static_cast<u32>(stream.value()), 0};
    const auto personality = std::exchange(resources.personality, sched::UserPersonality::linux);
    for (const bool sibling : {false, true})
    {
        if (sibling)
        {
            CHECK(scheduler.create_thread(1, process.leader().context) && process.live_count() == 2);
        }
        for (const u32 selector : {2U, 4U, 9U, 11U})
        {
            cycle();
            CHECK(kernel.posix().pwrite(file, std::as_bytes(std::span{words}), page).value() == sizeof(words));
            CHECK(tcp_socketcall(kernel, process, selector, word) && present(word));
        }
        // Unreadable words belong to the path that decodes the selector.
        size(1);
        CHECK(tcp_socketcall(kernel, process, 4, word) && tcp_socketcall(kernel, process, 13, 0));
        CHECK(!tcp_socketcall(kernel, process, 2, word) && !tcp_socketcall(kernel, process, 15, word));
        size(3);
    }
    resources.personality = personality;

    // A thread preempted in a page that a truncation revoked.
    native::shared_capture.set_entry(refusing_entry);
    const auto child = call(kernel, syscall::Number::fork, {});
    CHECK(child > 1);
    auto& preempted = *scheduler.find(child);
    auto& thread = preempted.leader();
    thread.syscall_pending = false;
    process.leader().native_frame.pc = hw::user_begin;
    // Steps until the child was entered, refused or finished once more.
    const auto step = [&]
    {
        const auto dispatched = thread.dispatch_count;
        for (usize i = 0; i < 8 && thread.dispatch_count == dispatched; ++i)
        {
            CHECK(native::step(kernel) && native::runtime_failure);
        }
        CHECK(thread.dispatch_count != dispatched);
    };
    thread.native_frame.pc = code + page + 16;
    for (const u32 round : {0U, 1U, 2U, 3U})
    {
        entry_refusal = round & 1 ? StatusCode::fault : StatusCode::not_found;
        // Or a sibling on another CPU restored it before the refusal is judged.
        restore_refused = round & 2;
        cycle();
        const auto entries = mock::entries;
        step();
        CHECK(preempted.live_count() == 1 && native::executable_address(preempted.resources(), code + page));
        CHECK(native::resolve_shm_fault(preempted.resources(), code + page) == Fault::none);
        while (mock::last_frame.pc != code + page + 16)
        {
            step();
        }
        CHECK(mock::entries > entries && preempted.live_count() == 1);
        mock::last_frame = {};
    }
    restore_refused = false;
    size(1);
    step();
    CHECK(preempted.state() == sched::ProcessState::zombie && (preempted.wait_status() & 127) == 7);
}

i32 udp_socket(Kernel& kernel)
{
    const auto fd = call(kernel, syscall::Number::socket, {OK_AF_INET, OK_SOCK_DGRAM, 0, 0, 0, 0});
    CHECK(fd >= 3 && kernel.native_udp().configured() && network.links == 1);
    return static_cast<i32>(fd);
}

// Halt after the preflight admitted the kernel's network state: the whole
// coordinator runs, the extension is stopped once and storage is sealed.
void network_halt(Kernel& kernel)
{
    CHECK(commit(kernel) == 0 && native_shutdown_pending() && !storage_seals);
    CHECK(kernel.poll_network().code() == StatusCode::denied);
    const std::array<std::byte, 64> frame{};
    CHECK(kernel.transmit_datagram(frame).code() == StatusCode::denied);
    advance(kernel);
    CHECK(boundary_status && boundary_action == SystemPowerAction::halt);
    CHECK(storage_seals == 1 && sealed_action == SystemPowerAction::halt && network.stops == 1);
    CHECK(native::shutdown_report(kernel).retirement_completed && kernel.native_udp().active_sockets() == 0);
}

// The reported case: a program used a UDP socket (libuuid's MAC lookup) and
// closed it. The configured link alone must not refuse the halt.
void udp_closed(Kernel& kernel)
{
    const auto fd = udp_socket(kernel);
    CHECK(kernel.native_udp().active_sockets() == 1);
    CHECK(kernel.posix().close(fd) && kernel.native_udp().active_sockets() == 0);
    CHECK(kernel.poll_network() && kernel.native_udp_executor().activated());
    CHECK(kernel.shutdown_preflight_producers());
    rng.during([&] { CHECK(prepare(kernel) == 1); });
    CHECK(network.preflights == 2 && !network.revalidations);
    network.busy_samples = 3;
    network_halt(kernel);
    CHECK(network.tx_samples == 4 && network.revalidations == 1);
}

// An idle endpoint of the original init is closed by native retirement and
// the resource drain, which the producer check verifies after the drain.
void udp_open(Kernel& kernel)
{
    static_cast<void>(udp_socket(kernel));
    CHECK(kernel.poll_network());
    CHECK(prepare(kernel) == 1 && kernel.native_udp().active_sockets() == 1);
    network_halt(kernel);
}

// A built-in module's inspection falls between the owner checks and the
// extension's: no other CPU may open a socket there.
struct GateWitness final : KernelModule
{
    [[nodiscard]] ModuleManifest manifest() const override
    {
        return {"gate-witness"};
    }

    [[nodiscard]] Status shutdown_preflight() const override
    {
        CHECK(net::service_gate.owned_by_current_cpu());
        ++inspected;
        return {};
    }

    mutable usize inspected{};
};

// PREPARE runs on PID 1's deadline. A network call that waits for entropy on
// another CPU refuses the inspection (EBUSY), which does not wait for it. The
// request is made past the dispatch, whose own socket lookups do wait.
void udp_gate(Kernel& kernel)
{
    static_cast<void>(udp_socket(kernel));
    CHECK(kernel.poll_network());
    std::atomic<bool> holding{}, done{}, released{};
    std::thread caller(
        [&]
        {
            const smp::ScopedHostedCpu remote{1};
            const net::ServiceScope service;
            holding = true;
            for (usize pass = 0; pass < 3000 && !done; ++pass)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            released = true;
        }
    );
    while (!holding)
    {
        std::this_thread::yield();
    }
    const auto refused = prepare_native_power(kernel, OK_POWER_HALT);
    const bool waited = released;
    done = true;
    caller.join();
    CHECK(refused.status().code() == StatusCode::busy && !waited && commit(kernel) == -22);
    unchanged(kernel, 0);
    static GateWitness witness;
    CHECK(kernel.kernel_modules().register_module(witness));
    CHECK(prepare(kernel) == 1 && witness.inspected == 1);
    network_halt(kernel);
    CHECK(witness.inspected > 1);
}

// Lose the completion interrupt after consuming the sender's post.
void udp_inflight(Kernel& kernel)
{
    const auto fd = udp_socket(kernel);
    network.probe_during_poll = true;
    CHECK(kernel.poll_network() && network.during_poll.code() == StatusCode::busy);
    network.probe_during_poll = false;
    interrupt::drive_events(interrupt::EventSource::network);
    network.transmit = Status::would_block("hosted NIC ring is full");
    const std::array<std::byte, 64> frame{};
    CHECK(kernel.transmit_datagram(frame) && kernel.transmit_backlog().pending == 1);
    const auto queued = kernel.network_statistics();
    CHECK(queued.pending == 1 && queued.queued == 1 && !queued.flushed);
    CHECK(kernel.posix().close(fd));
    CHECK(kernel.shutdown_preflight_producers(true).code() == StatusCode::busy);
    network.capability = Status::unsupported("hosted NIC needs reset");
    CHECK(prepare(kernel) == -95 && commit(kernel) == -22);
    unchanged(kernel, 0);
    network.capability = {};
    CHECK(kernel.poll_network() && kernel.transmit_backlog().pending == 1);
    const auto reaps = network.reaps, receives = network.receives;
    network.release_credit = true;
    CHECK(kernel.poll_network() && !kernel.transmit_backlog().pending);
    CHECK(network.reaps == reaps + 1 && network.receives == receives);
    CHECK(kernel.poll_network() && network.reaps == reaps + 1 && network.receives == receives);
    const auto drained = kernel.network_statistics();
    CHECK(!drained.pending && drained.flushed == 1 && queued.pending == 1);
    CHECK(!net::service_gate.owned_by_current_cpu());
    std::thread sender(
        [&]
        {
            const smp::ScopedHostedCpu remote{1};
            for (usize n = 0; n < 1000; ++n)
            {
                const net::ServiceScope service;
                CHECK(kernel.transmit_datagram(frame));
            }
        }
    );
    u64 previous = drained.direct;
    for (usize n = 0; n < 1000; ++n)
    {
        const auto sample = kernel.network_statistics();
        CHECK(sample.direct >= previous && sample.direct <= drained.direct + 1000 && !sample.pending);
        previous = sample.direct;
    }
    sender.join();
    CHECK(kernel.network_statistics().direct == drained.direct + 1000);
    CHECK(prepare(kernel) == 1);
    network_halt(kernel);
}

void udp_neighbours(Kernel& kernel)
{
    namespace wire = net::wire;
    const auto fd = udp_socket(kernel);
    const auto fd6 = call(kernel, syscall::Number::socket, {OK_AF_INET6, OK_SOCK_DGRAM, 0, 0, 0, 0});
    CHECK(fd6 >= 3);
    CHECK(kernel.poll_network());
    // DAD starts at the first clock sample after driver acceptance.
    CHECK(kernel.network_deadline() <= mock::now && kernel.poll_network());
    mock::now += 1'000'000'000;
    CHECK(kernel.poll_network() && kernel.network_interface().local(wire::link_local_from_mac(network.link.local_mac)));

    const auto send = [&](uptr socket, const auto& address)
    {
        std::memcpy(mock::memory.data() + 768, &address, sizeof(address));
        CHECK(
            call(
                kernel,
                syscall::Number::sendto,
                {socket, hw::user_begin + 128, 1, 0, hw::user_begin + 768, sizeof(address)}
            )
            == 1
        );
    };
    send(fd, ok_sockaddr_in{OK_AF_INET, {0, 53}, {192, 0, 2, 3}, {}});
    send(fd, ok_sockaddr_in{OK_AF_INET, {0, 53}, {192, 0, 2, 4}, {}});
    const auto& link = network.link;
    const auto peer = wire::link_local_from_mac(link.peer_mac);
    ok_sockaddr_in6 address{OK_AF_INET6, {0, 53}, {}, {}, 0};
    std::memcpy(address.address, peer.data(), peer.size());
    send(fd6, address);
    CHECK(kernel.posix().close(fd) && kernel.posix().close(static_cast<i32>(fd6)));
    auto& nic = kernel.network_interface();
    CHECK(nic.arp().pending() == 2 && nic.neighbours().pending() == 1);

    // Keep the first eight bytes of a fragmented datagram in reassembly.
    std::array<std::byte, 60> fragment{};
    auto ip = std::span{fragment}.subspan(14);
    const std::array<std::byte, 8> payload{};
    CHECK(wire::build_udp(ip, link.peer_ip, link.local_ip, 53, 40000, 7, 64, payload));
    wire::be16(ip, 2, 28);
    wire::be16(ip, 6, 0x2000);
    wire::be16(ip, 10, 0);
    wire::be16(ip, 10, wire::checksum(ip.first(20)));
    CHECK(wire::build_ethernet(fragment, link.local_mac, link.peer_mac, wire::ethertype_ipv4, 28));
    CHECK(nic.receive(fragment, nic.now()).family == net::Delivery::control);

    // One held packet reaches Ethernet between PREPARE and COMMIT.
    CHECK(prepare(kernel) == 1);
    std::array<std::byte, 60> reply{};
    auto arp =
        wire::build_arp(std::span{reply}.subspan(14), 2, link.peer_mac, {192, 0, 2, 3}, link.local_mac, link.local_ip);
    CHECK(arp && wire::build_ethernet(reply, link.local_mac, link.peer_mac, wire::ethertype_arp, arp.value()));
    nic.receive(reply, mock::now / 1'000'000);
    CHECK(kernel.poll_network() && nic.arp().pending() == 1 && nic.neighbours().pending() == 1);
    CHECK(!kernel.transmit_backlog().pending);
    CHECK(commit(kernel) == 0 && native_shutdown_loss().frames == 2);
    CHECK(commit(kernel) == 0 && native_shutdown_loss().frames == 2);
    advance(kernel);
    CHECK(boundary_status && storage_seals == 1 && !native_shutdown_loss().stages);
    CHECK(!nic.up() && !nic.arp().pending() && !nic.neighbours().pending() && !nic.control_pending());
    CHECK(kernel.network_deadline() == ~u64{0});
}

// TCP owners stay refused; a closed stream leaves only the network clock,
// which is not an owner.
void tcp_owner(Kernel& kernel)
{
    CHECK(kernel.activate_native_tcp());
    auto stream = kernel.native_tcp_operations().open(1);
    CHECK(stream);
    CHECK(kernel.native_tcp().active_streams() == 1);
    CHECK(prepare(kernel) == -95 && commit(kernel) == -22);
    unchanged(kernel, 0);
    CHECK(kernel.posix().close(stream.value()) && kernel.native_tcp().active_streams() == 0);
    CHECK(prepare(kernel) == 1);
    network_halt(kernel);
}

// Drive the real endpoint table with an independent peer. Keep the last
// reference until the state is observable, then revoke it without polling.
void tcp_closing(Kernel& kernel, std::string_view mode)
{
    namespace wire = net::wire;
    using net::tcp::Endpoint;
    using net::tcp::State;
    using wire::tcp_ack;
    using wire::tcp_fin;
    using wire::tcp_syn;

    constexpr usize pages = 128;
    alignas(4096) static std::byte ram[pages * 4096];
    static memory::FrameMetadataStorage<pages> metadata;
    static memory::FrameAllocator frames;
    static memory::SlabAllocator slab;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes) && slab.initialize(frames, pages, 0));
    auto& table = kernel.native_tcp().endpoints();
    CHECK(table.attach_storage(slab));
    CHECK(kernel.activate_native_tcp());
    constexpr Endpoint local{network.link.local_ip, 40000}, peer{network.link.peer_ip, 80};
    std::array<std::byte, 1500> packet{};
    const std::array data{std::byte{42}};
    const auto receive = [&](u8 flags, u32 ack, wire::Bytes payload = {})
    {
        auto iss = [](Endpoint, Endpoint) -> Result<u32> { return 100; };
        auto length = wire::build_tcp(
            packet,
            peer.address.ipv4(),
            local.address.ipv4(),
            1,
            64,
            {peer.port, local.port, flags & tcp_syn ? 200u : 201u, ack, flags, 4096},
            {},
            payload
        );
        CHECK(length);
        auto result = table.ingest(std::span{packet}.first(length.value()), table.now(), iss);
        CHECK(result && result.value().matched && !result.value().dropped);
    };
    const auto transmit = [&](u8 flags)
    {
        auto next = table.prepare(packet, table.now());
        CHECK(next && next.value());
        auto ip = wire::ipv4(std::span{packet}.first(next.value()->length));
        CHECK(ip);
        auto segment = wire::tcp(ip.value());
        CHECK(segment && (segment.value().fields.flags & flags) == flags);
        CHECK(table.complete(next.value()->ticket, true, table.now()));
    };
    if (mode == "tcp-listener")
    {
        auto listener = table.listen(local, 2);
        CHECK(listener && prepare(kernel) == -95);
        receive(tcp_syn, 0);
        transmit(tcp_syn | tcp_ack);
        receive(tcp_ack, 101);
        auto child = table.prepare_accept(listener.value());
        CHECK(child && table.release(listener.value(), table.now()));
        CHECK(!table.pools().listeners && table.pools().retiring == 1);
        CHECK(prepare(kernel) == -95);
        CHECK(table.cancel_accept(child.value().ticket) && !table.pools().connections);
    }
    else
    {
        auto opened = table.connect(local, peer, 100, table.now());
        CHECK(opened);
        const auto handle = opened.value();
        transmit(tcp_syn);
        receive(tcp_syn | tcp_ack, 101);
        transmit(tcp_ack);
        const auto snapshot = [&]
        {
            auto state = table.state(handle);
            CHECK(state);
            return state.value().transport;
        };
        CHECK(snapshot().state == State::established);
        if (mode == "tcp-retry")
        {
            CHECK(table.write(handle, data));
            transmit(tcp_ack);
            CHECK(table.tick(snapshot().retransmit_deadline));
            transmit(tcp_ack);
            CHECK(snapshot().retransmissions == 1 && snapshot().send_buffered == 1);
        }
        else if (mode == "tcp-reset")
        {
            receive(tcp_ack, 101, data);
            CHECK(snapshot().receive_buffered == 1);
        }
        else if (mode == "tcp-close-wait" || mode == "tcp-last-ack")
        {
            receive(tcp_fin | tcp_ack, 101);
            CHECK(snapshot().state == State::close_wait);
            if (mode == "tcp-last-ack")
            {
                CHECK(table.shutdown_write(handle));
                transmit(tcp_fin | tcp_ack);
                CHECK(snapshot().state == State::last_ack);
            }
        }
        else if (mode != "tcp-established")
        {
            CHECK(table.shutdown_write(handle));
            transmit(tcp_fin | tcp_ack);
            CHECK(snapshot().state == State::fin_wait_1);
            if (mode == "tcp-fin-wait-2")
            {
                receive(tcp_ack, 102);
                CHECK(snapshot().state == State::fin_wait_2);
            }
            else if (mode == "tcp-closing")
            {
                receive(tcp_fin | tcp_ack, 101);
                CHECK(snapshot().state == State::closing);
            }
            else if (mode == "tcp-time-wait")
            {
                receive(tcp_fin | tcp_ack, 102);
                CHECK(snapshot().state == State::time_wait);
            }
            else
            {
                CHECK(mode == "tcp-fin-wait-1");
            }
        }
        CHECK(prepare(kernel) == -95);
        CHECK(table.release(handle, table.now()) && table.pools().retiring == 1);
        if (mode == "tcp-reset")
        {
            auto reset = table.prepare(packet, table.now());
            CHECK(reset && reset.value() && prepare(kernel) == -95);
            CHECK(table.complete(reset.value()->ticket, false, table.now()));
        }
        CHECK(table.pools().connections == 1);
    }

    const auto before = table.pools();
    const auto submissions = network.submissions;
    CHECK(prepare(kernel) == 1);
    CHECK(table.pools().connections == before.connections && !table.pools().retired);
    network_halt(kernel);
    CHECK(!table.pools().connections && table.now() == before.monotonic_ms);
    CHECK(kernel.network_deadline() == ~u64{0} && network.submissions == submissions);
    const auto idle = slab.accounting();
    CHECK(!idle.large_allocations && !idle.failures);
    for (const auto& bucket : idle.classes)
    {
        CHECK(!bucket.live_objects);
    }
}

// A retired link keeps refusing: its NIC owner is in an unknown state.
void link_retired(Kernel& kernel)
{
    const auto fd = udp_socket(kernel);
    CHECK(kernel.posix().close(fd));
    network.poll_failure = StatusCode::fault;
    CHECK(!kernel.poll_network() && kernel.native_ethernet_executor().state().retired);
    CHECK(prepare(kernel) == -95 && commit(kernel) == -22);
    unchanged(kernel, 0);
}
} // namespace

namespace ok::detail
{
[[noreturn]] void desktop_loop(bool)
{
    NativeShutdownBoundary boundary;
    auto result = advance_native_shutdown(*boundary_kernel, boundary);
    boundary_status = result ? Status{} : result.status();
    boundary_action = result ? result.value() : consume_failed_shutdown(boundary);
    if (!result)
    {
        CHECK(native_shutdown_abandoned() && consume_failed_shutdown(boundary) == SystemPowerAction::none);
    }
    std::longjmp(boundary_escape, 1);
}
} // namespace ok::detail

extern "C" ok::Status ok_boot_entropy(ok::posix::PosixService& service)
{
    const auto file = service.open("/dev/shm/boot", posix::o_CREAT | posix::o_RDWR, 0600);
    CHECK(file && service.ftruncate(file.value(), 1) && service.close(file.value()));
    entropy_called = true;
    return {};
}

ok::Status NetworkExtension::shutdown_storage_capability(ok::fs::VirtualFileSystem&, ok::SystemPowerAction action)
{
    CHECK(action == SystemPowerAction::halt || action == SystemPowerAction::reboot);
    storage_cpu = smp::current_cpu();
    ++storage_preflights;
    return storage_pending ? Status::busy("outstanding storage request") : storage_status;
}

ok::Status NetworkExtension::shutdown_storage_preflight(ok::fs::VirtualFileSystem& vfs, ok::SystemPowerAction action)
{
    CHECK(block.available == block.used);
    return shutdown_storage_capability(vfs, action);
}

ok::Status NetworkExtension::shutdown_storage_seal(
    ok::fs::VirtualFileSystem&,
    const ok::ShutdownStorageBarrier& barrier
)
{
    ++storage_seals;
    sealed_action = barrier.ticket().action;
    return {};
}

int main(int argc, char** argv)
{
    CHECK(argc == 2);
    static Kernel kernel;
    const std::string_view mode{argv[1]};
    setup(kernel, &network, mode == "halt" || mode == "revoked");
    if (mode == "wire")
    {
        wire(kernel);
    }
    else if (mode == "policy")
    {
        policy(kernel);
    }
    else if (mode == "preflight")
    {
        preflight(kernel);
    }
    else if (
        mode == "module-defunct" || mode == "module-attached" || mode == "module-unattached" || mode == "module-reset"
        || mode == "module-stuck"
    )
    {
        module_shutdown(kernel, mode);
    }
    else if (mode.starts_with("module-"))
    {
        auto& loader = native_module_loader();
        static usize probes{}, checks{}, stops{};
        std::string trace;
        shutdown_trace = &trace;
        static bool fail{};
        fail = mode == "module-failure";
        const auto hook = +[](ModuleShutdownPhase phase) -> Status
        {
            if (phase == ModuleShutdownPhase::capability)
            {
                CHECK(shutdown_trace->ends_with("phase=capability module=keyboard\n"));
                ++probes;
                return {};
            }
            if (phase == ModuleShutdownPhase::preflight)
            {
                CHECK(shutdown_trace->ends_with("phase=preflight module=keyboard\n"));
                ++checks;
                return {};
            }
            CHECK(shutdown_trace->ends_with("phase=stop module=keyboard\n"));
            ++stops;
            CHECK(!storage_seals && !interrupt::platform_irqs_started());
            return fail ? Status::fault("reset failed") : Status{};
        };
        HostedModuleInventory::seed(loader, mode == "module-unknown" ? nullptr : hook);
        if (fail)
        {
            HostedModuleInventory::add_failure(
                loader,
                [](ModuleShutdownPhase phase) -> Status
                {
                    if (phase != ModuleShutdownPhase::stop)
                    {
                        return {};
                    }
                    CHECK(!stops && shutdown_trace->ends_with("phase=stop module=speaker\n"));
                    return Status::io_error("speaker refused");
                }
            );
        }
        CHECK(!loader.shutdown_stop());
        if (mode == "module-unknown")
        {
            CHECK(prepare(kernel) < 0);
            unchanged(kernel, 0);
        }
        else
        {
            CHECK(prepare(kernel) == 1 && commit(kernel) == 0);
            CHECK(probes == 1 && !checks && !stops);
            advance(kernel);
            CHECK(checks == 1 && stops == 1 && !loader.shutdown_stop());
            CHECK(!loader.acquire_device(ModuleDeviceClass::input, "keyboard", "model"));
            CHECK(boundary_status.ok() != fail && storage_seals == (!fail ? 1u : 0u));
            CHECK(
                !fail
                || (boundary_status.code() == StatusCode::io_error && boundary_status.message() == "speaker refused")
            );
        }
        shutdown_trace = nullptr;
    }
    else if (mode == "pending")
    {
        pending(kernel);
    }
    else if (mode == "periodic" || mode == "periodic-failure" || mode == "periodic-timeout")
    {
        periodic_shutdown(kernel, mode);
    }
    else if (mode == "console")
    {
        console(kernel);
    }
    else if (mode == "control")
    {
        control_references(kernel);
    }
    else if (mode == "reservations")
    {
        reservations(kernel);
    }
    else if (mode == "reboot")
    {
        clean_action(kernel, OK_POWER_REBOOT);
    }
    else if (mode == "halt")
    {
        named_memory(kernel);
        clean_action(kernel, OK_POWER_HALT);
        CHECK(!kernel.vfs().shm_mounted() && !native::shared_files.ledger().files);
    }
    else if (mode == "revoked")
    {
        revoked_pages(kernel);
    }
    else if (mode == "reboot-preflight")
    {
        reboot_preflight(kernel);
    }
    else if (mode == "window-checkpoint")
    {
        struct Keyboard final : display::InputDevice
        {
            u32 capabilities() const override
            {
                return 1U << OK_INPUT_TYPE_KEY;
            }

            usize poll(std::span<display::InputSample>) override
            {
                return 0;
            }

            Status deactivate() override
            {
                return ++attempts == 1 ? Status::busy("keyboard still active") : Status{};
            }

            usize attempts{};
        };

        static Keyboard keyboard;
        static fs::DeviceFileSystem devices;
        CHECK(kernel.vfs().mount("/dev", devices.root()));
        constexpr usize pages = 512;
        alignas(65536) static std::byte ram[pages * 4096];
        static memory::FrameMetadataStorage<pages> metadata;
        static memory::FrameAllocator frames;
        static memory::SlabAllocator slab;
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
        CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes) && slab.initialize(frames, 128, 0));
        CHECK(native_module_loader().module_memory().bind(frames, &slab, 0));
        CHECK(window::start_service());
        auto& seat = display::seat();
        CHECK(seat.add_input(keyboard, "input") && seat.acquire(1, [](display::SeatPid) { return true; }));
        const auto window = kernel.posix().open("/dev/windows", posix::o_RDWR);
        CHECK(window);
        const ok_window_connect
            request{sizeof(ok_window_connect), OK_WINDOW_UAPI_VERSION, OK_WINDOW_ROLE_COMPOSITOR, 0, {}};
        std::memcpy(mock::memory.data(), &request, sizeof(request));
        CHECK(
            call(
                kernel,
                syscall::Number::ioctl,
                {static_cast<uptr>(window.value()), OK_WINDOW_IOC_CONNECT, hw::user_begin}
            )
            == 0
        );
        CHECK(seat.release(1).code() == StatusCode::busy && !seat.holder() && seat.retirement_pending());
        static_cast<void>(udp_socket(kernel));
        network.transmit = Status::would_block();
        network.release_credit = true;
        network.busy_samples = 2;
        const std::array<std::byte, 64> frame{};
        CHECK(kernel.transmit_datagram(frame) && kernel.transmit_backlog().pending == 1);
        CHECK(fs::kernel_module_files.statistics().files == 1);
        periodic_shutdown(kernel, mode, &seat);
        CHECK(keyboard.attempts == 2 && !fs::kernel_module_files.statistics().files);
        CHECK(!kernel.native_udp().active_sockets() && kernel.network_statistics().flushed == 1);
        CHECK(network.stops == 1 && !storage_pending && !native_shutdown_loss().frames);
    }
    else if (mode == "udp-closed")
    {
        udp_closed(kernel);
    }
    else if (mode == "display-late" || mode == "display-seal")
    {
        rescue_transfer.busy_at = mode == "display-late" ? 1 : 2;
        CHECK(prepare(kernel) == 1 && commit(kernel) == 0);
        advance(kernel);
        CHECK(native::shutdown_retirement_completed && rescue_transfer.after_retirement == rescue_transfer.busy_at);
        CHECK(boundary_status.code() == StatusCode::busy && !storage_seals);
    }
    else if (mode == "display-refused" || mode == "display-stuck")
    {
        // An unfinished transfer refuses PREPARE and, after COMMIT, the seal.
        // A refused one left the device nothing.
        rescue_transfer.inspected = Status::busy("hosted transfer");
        CHECK(prepare(kernel) == -16 && commit(kernel) == -22 && !rescue_transfer.waits);
        rescue_transfer.inspected = {};
        const bool stuck = mode == "display-stuck";
        rescue_transfer.finished = stuck ? Status::busy("hosted transfer") : Status::io_error("hosted refusal");
        auto& seat = display::seat();
        CHECK(seat.acquire(1, [](display::SeatPid) { return true; }));
        CHECK(prepare(kernel) == 1 && commit(kernel) == -16);
        CHECK(seat.holds(1) && !native_shutdown_pending() && !rescue_transfer.waits);
        CHECK(seat.release(1) && commit(kernel) == 0);
        advance(kernel);
        CHECK(rescue_transfer.waits == 1 && network.stops == 1);
        CHECK(rescue_transfer.after_retirement == (stuck ? 0u : 2u));
        CHECK(rescue_transfer.inspections == 2 + rescue_transfer.after_retirement);
        CHECK(boundary_status.ok() != stuck && storage_seals == !stuck && boundary_action == SystemPowerAction::halt);
    }
    else if (mode == "udp-neighbours")
    {
        udp_neighbours(kernel);
    }
    else if (mode == "udp-gate")
    {
        udp_gate(kernel);
    }
    else if (mode == "udp-fault")
    {
        static_cast<void>(udp_socket(kernel));
        CHECK(prepare(kernel) == 1);
        network.transmit = Status::would_block();
        network.busy_samples = 1;
        network.tx_fault = true;
        const std::array<std::byte, 64> frame{};
        CHECK(kernel.transmit_datagram(frame));
        CHECK(commit(kernel) == 0 && network.tx_samples == 1);
        CHECK(!kernel.network_statistics().pending && native_shutdown_loss().frames == 3);
        advance(kernel);
        CHECK(boundary_status.code() == StatusCode::fault && !storage_seals);
        CHECK(native_shutdown_loss().stages && boundary_action == SystemPowerAction::halt);
    }
    else if (mode == "udp-stuck")
    {
        const auto fd = udp_socket(kernel);
        network.busy_samples = ~usize{};
        network.owners = 8;
        const std::array<std::byte, 64> frame{};
        for (usize i = 0; i < network.owners; ++i)
        {
            CHECK(kernel.transmit_datagram(frame));
        }
        network.transmit = Status::would_block();
        for (usize i = 0; i < 4; ++i)
        {
            CHECK(kernel.transmit_datagram(frame));
        }
        CHECK(kernel.posix().close(fd));
        CHECK(prepare(kernel) == 1 && kernel.transmit_backlog().pending == 4 && !network.tx_samples);
        CHECK(commit(kernel) == 0 && !kernel.transmit_backlog().pending);
        CHECK(kernel.transmit_backlog().dropped == 4);
        advance(kernel);
        // A cable nobody listens on costs its frames, not the clean storage.
        CHECK(boundary_status && network.tx_samples == 65536 && network.revalidations == 1);
        CHECK(network.stops == 1 && storage_seals == 1 && boundary_action == SystemPowerAction::halt);
        CHECK(native_shutdown_loss().frames == 12 && !native_shutdown_loss().stages);
    }
    else if (mode == "udp-submit-fault")
    {
        static_cast<void>(udp_socket(kernel));
        CHECK(prepare(kernel) == 1);
        network.transmit = Status::would_block();
        const std::array<std::byte, 64> frame{};
        CHECK(kernel.transmit_datagram(frame));
        network.transmit = Status::fault("hosted submission failure");
        CHECK(commit(kernel) == 0 && native_shutdown_loss().frames == 1);
        advance(kernel);
        CHECK(boundary_status.code() == StatusCode::fault && !storage_seals);
    }
    else if (mode == "udp-late" || mode == "udp-giveup")
    {
        static_cast<void>(udp_socket(kernel));
        network.transmit = Status::would_block();
        network.release_credit = mode == "udp-late";
        network.busy_samples = 2;
        const std::array<std::byte, 64> frame{};
        CHECK(kernel.transmit_datagram(frame) && kernel.transmit_datagram(frame));
        CHECK(prepare(kernel) == 1 && kernel.transmit_backlog().pending == 2);
        CHECK(commit(kernel) == 0 && !kernel.transmit_datagram(frame));
        const auto samples = network.tx_samples;
        CHECK(commit(kernel) == 0 && network.tx_samples == samples);
        const auto stats = kernel.network_statistics();
        CHECK(!stats.pending && stats.flushed + stats.dropped == 2);
        CHECK(stats.dropped == (network.release_credit ? 0u : 2u));
        CHECK(native_shutdown_loss().frames == stats.dropped && samples <= 65536);
        advance(kernel);
        CHECK(boundary_status && storage_seals && boundary_action == SystemPowerAction::halt);
    }
    else if (mode == "udp-secondary")
    {
        auto& scheduler = kernel.scheduler();
        CHECK(scheduler.configure_cpus(2) && scheduler.set_online_cpus(3));
        const smp::ScopedHostedCpu remote{1};
        CHECK(scheduler.activate_thread(1, scheduler.find(1)->leader().tid, 1));
        smp::arm_bkl_checks();
        CHECK(prepare(kernel) == -1 && !storage_preflights && !network.preflights);
        smp::bkl_lock();
        CHECK(prepare(kernel) == 1 && extension_cpu == 1 && storage_cpu == 1);
        static usize wakes{};
        const auto violations = smp::lock_violation_count(1);
        smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
        {
            CHECK(cpu == 0 && native_shutdown_pending() && smp::return_work[0].pending());
            ++wakes;
        };
        {
            const smp::ScopedHostedCpu boot{0};
            smp::return_work[0].begin();
            CHECK(smp::return_work[0].try_idle());
        }
        CHECK(commit(kernel) == 0 && native_shutdown_pending());
        CHECK(wakes == 1 && (smp::cpu_record(0).ipi_pending.load() & smp::ipi_device));
        CHECK(commit(kernel) == 0 && wakes == 1);
        {
            const smp::ScopedHostedCpu boot{0};
            smp::return_work[0].begin();
            auto& init = *scheduler.find(1);
            native::ReturnBudget turn{mock::now, ~u64{0}, 2};
            CHECK(!turn.available(kernel, init, init.leader()));
        }
        CHECK(smp::lock_violation_count(1) == violations);
        smp::detail::ipi_sender = nullptr;
        CHECK(native::shutdown_outer_boundary(kernel).code() == StatusCode::denied);
        smp::bkl_unlock();
    }
    else if (mode == "udp-open")
    {
        udp_open(kernel);
    }
    else if (mode == "udp-inflight")
    {
        udp_inflight(kernel);
    }
    else if (mode == "tcp-owner")
    {
        tcp_owner(kernel);
    }
    else if (mode.starts_with("tcp-"))
    {
        tcp_closing(kernel, mode);
    }
    else if (mode == "link-retired")
    {
        link_retired(kernel);
    }
    else
    {
        CHECK(false);
    }
    std::printf("NATIVE_POWER_DISPATCH_PASS mode=%s hosted=1 backend_mock=1 guest=0 isolation=0\n", argv[1]);
}
