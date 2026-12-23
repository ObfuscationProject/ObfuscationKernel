#pragma once
// The open file description's name for a module file (docs/modules/module-files.md):
// a slot of the kernel's module file table and its generation. The table
// (ok/fs/module_file_table.hpp) is the only owner of the record; a description
// holds one reference on it, dropped by its last release.
#include "ok/core/types.hpp"

namespace ok::sched
{
struct ModuleFileHandle
{
    u16 slot{0xffffu};
    u32 generation{0};

    [[nodiscard]] constexpr explicit operator bool() const
    {
        return slot != 0xffffu && generation != 0;
    }

    constexpr bool operator==(const ModuleFileHandle&) const = default;
};
} // namespace ok::sched
