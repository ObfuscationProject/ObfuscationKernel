#pragma once

#include "ok/core/types.hpp"

namespace ok::fs::ext4_detail::credits
{
// A stale hint can initialize one bitmap and descriptor before wrapping.
constexpr usize hint = 2;
// Data and up to three new tree blocks, plus both sides of each split.
constexpr usize mapping = 4 * 2 + 3 * 2;

constexpr usize write(usize blocks)
{
    return 2 + hint + blocks * mapping; // Inode and superblock shared by the page.
}

// A leaf and three index frames, plus a new leaf and two new nodes.
// Conversion from inline needs at most three new directory blocks too.
constexpr usize insert = 2 + hint + 4 + 3 * (mapping + 1);
constexpr usize create = insert + 3 + 3; // Child inode and optional directory or symlink block.
constexpr usize link = insert + 1;
constexpr usize rename = insert + 2 * 4 + 1;   // Source parent, moved directory and victim.
constexpr usize remove = 2 + 1 + 1 + 2 + hint; // Two inodes, superblock and optional inline conversion.
} // namespace ok::fs::ext4_detail::credits
