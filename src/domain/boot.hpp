#pragma once

#include "ok/core/types.hpp"

namespace ok
{
class Kernel;
class KernelExtension;

namespace domain
{
using Writer = void (*)(std::string_view);

// Each service has its own domain, with a worker, page tables and memory of its own.
enum class Place : u8
{
    network,
    graphics
};

inline constexpr usize places = 2;

void boot(Writer write);
[[nodiscard]] bool network_running();
void start_network(Kernel& kernel);
Status stop_domains();
// A driver package: its manifest, then its image. The caller has the right to load kernel code.
Status load_driver(Kernel& kernel, std::string_view path);
// The packages that a distribution put in its boot archive.
inline constexpr std::string_view boot_drivers[]{"/lib/modules/linux-net.okdrv", "/lib/modules/linux-gpu.okdrv"};
void load_boot_drivers(Kernel& kernel);
KernelExtension* network_device(Kernel& kernel);
// The argument is the place.
int worker(void* place);
Status create_worker(Place place);
Status join_worker(Place place);
// Asked by a worker about itself.
bool stopping();
void wake(Place place);
Status park(Place place, u64 timeout);
} // namespace domain
} // namespace ok
