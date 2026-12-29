#pragma once

#include "ok/core/types.hpp"

namespace ok::domain
{
using Writer = void (*)(std::string_view);
void boot(Writer write);
} // namespace ok::domain
