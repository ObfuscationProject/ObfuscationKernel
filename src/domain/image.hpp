#pragma once

#include "liblinux/split_net.h"
#include "ok/core/types.hpp"

#include <array>
#include <span>

namespace ok::domain
{
using Bytes = std::span<const u8>;
using Digest = std::array<u8, 32>;

enum class Authority : u8
{
    absent,
    exact,
    signed_manifest
};

struct Policy
{
    Authority authority{};
    Digest image{};
    Digest manifest{};
};

// The block fixture: one load of code.
struct Image
{
    alignas(LL_PAGE) u8 text[2 * LL_PAGE]{};
    usize size{};
    usize entry{};
};

// A driver: code, constants and data. The file stays where admission captured it, and its
// loads are mapped from there, so nothing is copied after the digest was taken.
struct Program
{
    static constexpr usize pages = 1 + LL_IMAGE_PAGES, capacity = pages * LL_PAGE;
    // One run of whole pages that belongs to the domain.
    u8* file{};
    // Offsets from LL_IMAGE_BASE: the end of the code itself, then of each load in whole pages.
    usize code{}, text{}, rodata{}, data{}, entry{};

    [[nodiscard]] const u8* image() const
    {
        return file + LL_PAGE;
    }
};

[[nodiscard]] Digest sha256(Bytes bytes);
[[nodiscard]] Status admit(Image& image, Bytes file, Bytes manifest, const Policy& policy);
[[nodiscard]] Status admit(Program& program, Bytes file, Bytes manifest, const Policy& policy, u32 target);
} // namespace ok::domain
