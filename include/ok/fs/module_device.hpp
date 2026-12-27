#pragma once
// What a /dev node of a native module names (docs/modules/module-files.md):
// a registered region's major and minor, and the module file table's node
// slot and generation that POSIX open passes back to the table.
#include "ok/core/types.hpp"

namespace ok::fs
{
struct ModuleDevice
{
    u32 major{};
    u32 minor{};
    u16 node{0xffffu};
    u32 generation{};

    [[nodiscard]] constexpr explicit operator bool() const
    {
        return node != 0xffffu;
    }

    constexpr bool operator==(const ModuleDevice&) const = default;
};
} // namespace ok::fs
