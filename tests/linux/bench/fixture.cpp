// The isolated SDK fixture has no distribution RNG module. Feed AT_RANDOM once per exec.
#include <ok/core/extension.hpp>
#ifdef OK_BENCH_DEVFS
#include <ok/fs/devfs.hpp>
#include <ok/fs/procfs.hpp>
#endif
#include <ok/posix/posix.hpp>

namespace
{
asm(".pushsection .rodata\nbench_random:\n.incbin \"entropy.bin\"\n.popsection");
extern "C" const std::byte bench_random[4096];

class BootBytes final : public ok::driver::EntropySource
{
    ok::usize used{};

public:
    ok::Status fill(std::span<std::byte> out) override
    {
        if (out.size() > sizeof(bench_random) - used)
        {
            return ok::Status::would_block("benchmark boot entropy exhausted");
        }
        for (auto& byte : out)
        {
            byte = bench_random[used++];
        }
        return {};
    }
};

constinit BootBytes bytes;
} // namespace

extern "C" ok::Status ok_boot_entropy(ok::posix::PosixService& posix)
{
    posix.set_entropy_source(&bytes);
    return {};
}

// A release image enters the service loop only when a boot extension is present.
namespace
{
class Fixture final : public ok::KernelExtension
{
public:
    ok::Status shutdown_storage_capability(ok::fs::VirtualFileSystem&, ok::SystemPowerAction) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_storage_preflight(ok::fs::VirtualFileSystem&, ok::SystemPowerAction) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_storage_seal(ok::fs::VirtualFileSystem&, const ok::ShutdownStorageBarrier&) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_capability(ok::Kernel&) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_transmit_idle(ok::Kernel&, ok::usize&) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_preflight(ok::Kernel&) override
    {
        return ok::Status::unsupported();
    }

    ok::Status shutdown_stop_producers(ok::Kernel&) override
    {
        return ok::Status::unsupported();
    }
};

constinit Fixture fixture;
} // namespace

extern "C" ok::KernelExtension* ok_boot_extension()
{
    return &fixture;
}

#ifdef OK_BENCH_DEVFS
namespace
{
constinit ok::fs::DeviceFileSystem devices;
} // namespace

extern "C" ok::Status ok_boot_filesystem(ok::fs::VirtualFileSystem& vfs)
{
    if (auto status = devices.attach_terminals(vfs); !status)
    {
        return status;
    }
    if (auto status = vfs.mount("/dev", devices.root()); !status)
    {
        return status;
    }
    return vfs.mount("/proc", ok::kernel_procfs.root());
}
#endif
