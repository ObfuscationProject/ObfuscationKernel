#pragma once

#include "ok/core/types.hpp"

namespace ok
{
class Kernel;
class KernelExtension;

namespace domain
{
using Writer = void (*)(std::string_view);
void boot(Writer write);
[[nodiscard]] bool network_running();
void start_network(Kernel& kernel);
Status stop_network();
// A driver package: its manifest, then its image. The caller has the right to load kernel code.
Status load_network_driver(Kernel& kernel, std::string_view path);
// The package that a distribution put in its boot archive, if it did.
inline constexpr std::string_view boot_driver{"/lib/modules/linux-net.okdrv"};
void load_boot_driver(Kernel& kernel);
KernelExtension* network_device(Kernel& kernel);
int worker(void*);
Status create_worker();
Status join_worker();
bool stopping();
void wake();
Status park(u64 timeout);
} // namespace domain
} // namespace ok
