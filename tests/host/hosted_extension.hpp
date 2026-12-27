#pragma once
#include "ok/core/extension.hpp"

namespace ok
{
// These hosted devices have no shutdown owner.
class HostedExtension : public KernelExtension
{
public:
    Status shutdown_capability(Kernel&) override
    {
        return Status::unsupported("hosted producer");
    }

    Status shutdown_transmit_idle(Kernel&, usize&) override
    {
        return Status::unsupported("hosted producer");
    }

    Status shutdown_preflight(Kernel&) override
    {
        return Status::unsupported("hosted producer");
    }

    Status shutdown_stop_producers(Kernel&) override
    {
        return Status::unsupported("hosted producer");
    }

    Status shutdown_storage_capability(fs::VirtualFileSystem&, SystemPowerAction) override
    {
        return Status::unsupported("hosted storage");
    }

    Status shutdown_storage_preflight(fs::VirtualFileSystem&, SystemPowerAction) override
    {
        return Status::unsupported("hosted storage");
    }

    Status shutdown_storage_seal(fs::VirtualFileSystem&, const ShutdownStorageBarrier&) override
    {
        return Status::unsupported("hosted storage");
    }
};
} // namespace ok
