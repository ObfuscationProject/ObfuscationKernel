#pragma once

#include "liblinux/split_block.h"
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

struct Image
{
    alignas(LL_PAGE) u8 text[2 * LL_PAGE]{};
    usize size{};
    usize entry{};
};

[[nodiscard]] Digest sha256(Bytes bytes);
[[nodiscard]] Status admit(Image& image, Bytes file, Bytes manifest, const Policy& policy);
} // namespace ok::domain
