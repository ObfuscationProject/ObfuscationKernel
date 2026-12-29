#pragma once
#include "ok/core/fixed.hpp"

namespace ok::fs
{
class RamNode;
} // namespace ok::fs

namespace ok::fs::notify
{
struct Key
{
    const void* filesystem{};
    u64 inode{};
    bool operator==(const Key&) const = default;
};

// Weak identity and the particular directory entry used by this open.
struct Alias
{
    Key self{}, parent{};
    const RamNode* original{}; // Pinned by the opening or installed description.
    FixedString<256> name{};
    u32 changes{}; // The parent's count of moves and removals before the lookup.
    u16 slot{};    // Of the open description. A path operation has none.
    bool directory{}, unlinked{}, opened{}, truncated{};

    void reset()
    {
        self = parent = {};
        original = nullptr;
        name.clear();
        changes = 0;
        directory = unlinked = opened = truncated = false;
    }
};

// A path operation has no description slot. While it can still report, the
// service keeps its name current through this list.
struct PathAlias : Alias
{
    PathAlias* next{};
    bool followed{};
};

// Header-only mounted metadata operations publish at their final epoch change.
struct MountedChange
{
    enum class Kind
    {
        create,
        remove,
        move,
        retire
    };
    Kind kind;
    Key parent{};
    std::string_view name{};
    bool directory{};
    Key source{}, destination{};
    std::string_view replacement{};
    Key victim{};
    Alias* opener{}; // The open that creates this file.
};

using Finish = void (*)(const MountedChange*);

// Standalone metadata models can link without the VFS.
#if !defined(OK_KERNEL_FREESTANDING) && !defined(OK_NATIVE_MODULE_BUILD)
__attribute__((weak))
#endif
Finish order_mounted(const MountedChange& change);

class MountedPublication final : private NonCopyable
{
    const MountedChange* change_;
    Finish finish_{};

public:
    explicit MountedPublication(const MountedChange* change)
        : change_(change)
    {
#if !defined(OK_KERNEL_FREESTANDING) && !defined(OK_NATIVE_MODULE_BUILD)
        if (!order_mounted)
        {
            return;
        }
#endif
        if (change)
        {
            finish_ = order_mounted(*change);
        }
    }

    bool accepted{};

    ~MountedPublication()
    {
        if (finish_)
        {
            finish_(accepted ? change_ : nullptr);
        }
    }
};
} // namespace ok::fs::notify
