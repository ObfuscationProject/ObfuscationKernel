#include "ok/core/native_shutdown.hpp"

#include "ok/arch/terminal_power.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/shutdown_storage.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/native_power_profile.hpp"
#include "ok/user/runtime.hpp"
#include "shutdown_commit.hpp"

#include <atomic>

namespace ok::user
{
class NativeShutdownServices final
{
public:
    Kernel* kernel{};
    ShutdownOwner owner{};
    ShutdownTicket ticket{};
    u32 power_token{};
    usize abandoned_frames{};
    Status transmit_status{};
    const NativeShutdownBoundary* boundary{};

    Status preflight(SystemPowerAction action)
    {
        if (!kernel)
        {
            return Status::unsupported("native shutdown action has no qualified backend");
        }
        if (auto status = arch::preflight_terminal_power_action(action); !status)
        {
            return status;
        }
        if (!kernel->extension())
        {
            return Status::unsupported("native shutdown has no original storage service");
        }
        if (auto status = native::shutdown_preflight(*kernel, owner); !status)
        {
            return status;
        }
        const bool revalidating = native_shutdown_pending();
        if (revalidating)
        {
            if (!transmit_status)
            {
                return transmit_status;
            }
            if (auto status = native::shutdown_check_commit(*kernel, owner); !status)
            {
                return status;
            }
        }
        if (auto status = kernel->shutdown_preflight_producers(revalidating); !status)
        {
            return status;
        }
        return revalidating ? kernel->extension()->shutdown_storage_preflight(kernel->vfs(), action)
                            : kernel->extension()->shutdown_storage_capability(kernel->vfs(), action);
    }

    Status check_commit(ShutdownOwner original)
    {
        return kernel && original == owner ? native::shutdown_check_commit(*kernel, owner)
                                           : Status::denied("shutdown runtime owner differs");
    }

    Status check_outer_boundary()
    {
        if (!boundary || !kernel)
        {
            return Status::denied("shutdown is outside the desktop outer boundary");
        }
        if (auto status = native::shutdown_outer_boundary(*kernel); !status)
        {
            return status;
        }
        // Only the committed outer loop can drain before storage revalidation.
        return fs::stop_storage_housekeeping();
    }

    Status close_admission()
    {
        if (auto status = check_outer_boundary(); !status)
        {
            return status;
        }
        if (auto status = native::shutdown_close_admission(*kernel); !status)
        {
            return status;
        }
        return kernel->shutdown_close_admission();
    }

    Status stop_producers()
    {
        return kernel->shutdown_stop_producers();
    }

    Status retire_native()
    {
        return native::shutdown_retire(*kernel);
    }

    Status drain_resources()
    {
        if (auto status = kernel->scheduler().drain_all_resources(); !status)
        {
            return status;
        }
        if (auto status = kernel->shutdown_verify_producers_stopped(); !status)
        {
            return status;
        }
        if (auto status = kernel->vfs().shutdown_reference_status(); !status)
        {
            return status;
        }
        // Linked files still own native frames until the mount goes away.
        if (auto status = kernel->vfs().detach_shm(); !status)
        {
            return status;
        }
        if (auto status = kernel->vfs().retire_ram_contents(); !status)
        {
            return status;
        }
        return native::shutdown_verify_drained(*kernel);
    }

    Status seal_storage()
    {
        if (auto status = check_outer_boundary(); !status)
        {
            return status;
        }
        if (auto status = native::shutdown_verify_drained(*kernel); !status)
        {
            return status;
        }
        if (auto status = kernel->shutdown_verify_producers_stopped(); !status)
        {
            return status;
        }
        if (auto status = kernel->vfs().shutdown_reference_status(); !status)
        {
            return status;
        }
        const ShutdownStorageBarrier barrier{ticket};
        if (auto status = kernel->extension()->shutdown_storage_seal(kernel->vfs(), barrier); !status)
        {
            return status;
        }
        return kernel->shutdown_playback_status();
    }
};
} // namespace ok::user

namespace ok
{
namespace
{
// Freestanding entry does not run hosted dynamic initialization. Require the
// service reference and all admission state to exist in the linked image.
// Unlocked steps never inspect the coordinator's BKL-owned phase.
constinit std::atomic<bool> pending{}, abandoned{};
constinit user::NativeShutdownServices services{};
constinit ShutdownCoordinator<user::NativeShutdownServices> coordinator{services};
} // namespace

Result<ShutdownTicket> prepare_native_shutdown(Kernel& kernel, SystemPowerAction action)
{
    auto caller = user::native::shutdown_caller(kernel);
    if (!caller)
    {
        return caller.status();
    }
    if (!services.kernel)
    {
        if (auto status = coordinator.bind_original_init(caller.value().owner); !status)
        {
            return status;
        }
        services.kernel = &kernel;
        services.owner = caller.value().owner;
    }
    if (services.kernel != &kernel)
    {
        return Status::denied("shutdown kernel instance differs");
    }
    auto prepared = coordinator.prepare(caller.value(), action);
    if (prepared)
    {
        services.ticket = prepared.value();
    }
    return prepared;
}

Status commit_native_shutdown(Kernel& kernel, ShutdownTicket ticket)
{
    if (services.kernel != &kernel)
    {
        return Status::denied("shutdown kernel instance differs");
    }
    // The ownership report takes the signal gate before we enter the network gate.
    return detail::commit_and_notify(
        coordinator,
        user::native::shutdown_caller(kernel),
        ticket,
        [&]
        {
            // Finish the last ordinary poll before closing admission to the poller.
            const net::ServiceScope service;
            pending.store(true, std::memory_order_release);
            services.transmit_status = kernel.shutdown_drain_transmit(services.abandoned_frames);
        }
    );
}

Result<u32> prepare_native_power(Kernel& kernel, u32 action)
{
    // Authenticate even a repeated or malformed request before inspecting the
    // boot-local selector. The token is neither a secret nor caller identity.
    auto caller = user::native::shutdown_caller(kernel);
    if (!caller)
    {
        return caller.status();
    }
    SystemPowerAction selected{};
    switch (action)
    {
        case OK_POWER_HALT:
            selected = SystemPowerAction::halt;
            break;
        case OK_POWER_REBOOT:
            selected = SystemPowerAction::reboot;
            break;
        case OK_POWER_POWEROFF:
            selected = SystemPowerAction::poweroff;
            break;
        default:
            return Status::invalid_argument("unknown native power action");
    }
    auto prepared = prepare_native_shutdown(kernel, selected);
    if (!prepared)
    {
        return prepared.status();
    }
    // The coordinator permits one reservation for one boot lifetime, without
    // cancellation or reset. Its exact pointer-bearing ticket remains private.
    static_assert(OK_POWER_TOKEN_MAX == user::native_power_token_limit);
    services.power_token = 1;
    return services.power_token;
}

Status commit_native_power(Kernel& kernel, u32 token)
{
    auto caller = user::native::shutdown_caller(kernel);
    if (!caller)
    {
        return caller.status();
    }
    if (!token || token > user::native_power_token_limit || !services.power_token || token != services.power_token)
    {
        return Status::invalid_argument("native power token is not the original reservation");
    }
    return commit_native_shutdown(kernel, services.ticket);
}

ShutdownLoss native_shutdown_loss()
{
    return {services.abandoned_frames, coordinator.abandoned_stages()};
}

SystemPowerAction consume_failed_shutdown(const NativeShutdownBoundary&)
{
    const auto action = smp::current_cpu() == 0 ? coordinator.consume_failed_action() : SystemPowerAction::none;
    if (action != SystemPowerAction::none)
    {
        // A failure before hotplug may leave secondaries asleep in their outer loops.
        abandoned.store(true, std::memory_order_release);
        for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
    return action;
}

bool native_shutdown_abandoned()
{
    return abandoned.load(std::memory_order_acquire);
}

bool native_shutdown_pending()
{
    return pending.load(std::memory_order_acquire);
}

Result<SystemPowerAction> advance_native_shutdown(Kernel& kernel, const NativeShutdownBoundary& boundary)
{
    if (!coordinator.must_hold())
    {
        return SystemPowerAction::none;
    }
    if (services.kernel != &kernel)
    {
        return Status::denied("shutdown kernel instance differs");
    }

    struct Scope
    {
        user::NativeShutdownServices& services;

        explicit Scope(user::NativeShutdownServices& value, const NativeShutdownBoundary& token)
            : services(value)
        {
            services.boundary = &token;
        }

        ~Scope()
        {
            services.boundary = nullptr;
        }
    } scope{services, boundary};

    if (auto status = coordinator.advance(); !status)
    {
        return status;
    }
    return coordinator.consume_action();
}
} // namespace ok
