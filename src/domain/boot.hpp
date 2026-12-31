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
KernelExtension* network_device(Kernel& kernel);
int worker(void*);
Status create_worker();
Status join_worker();
bool stopping();
void wake();
Status park(u64 timeout);
} // namespace domain
} // namespace ok
