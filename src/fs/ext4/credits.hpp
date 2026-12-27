#pragma once

#include "ok/core/types.hpp"

namespace ok::fs::ext4_detail::credits
{
// A stale hint can initialize one bitmap and descriptor before wrapping.
constexpr usize hint = 2;
// Data and up to three new tree blocks, plus both sides of each split.
constexpr usize mapping = 4 * 2 + 3 * 2;

constexpr usize write(usize blocks, bool convert_inline = false)
{
    return 2 + hint + blocks * mapping + (convert_inline ? 2 : 0); // Inode and superblock shared by the page.
}

// A leaf and three index frames, plus a new leaf and two new nodes.
// Conversion from inline needs at most three new directory blocks too.
constexpr u32 insert_allocations = 3 * 4; // Up to three new mappings with their tree blocks.
constexpr usize insert = 2 + hint + 4 + 3 * (mapping + 1);
constexpr usize create = insert + 3 + 3; // Child inode and optional directory or symlink block.
constexpr usize link = insert + 1;
constexpr usize rename = insert + 2 * 4 + 1;   // Source parent, moved directory and victim.
constexpr usize remove = 2 + 1 + 1 + 2 + hint; // Two inodes, superblock and optional inline conversion.

// Finish the last group, unwind and collapse three levels, then retire the orphan.
constexpr usize prune = 32;
constexpr usize truncate = prune - 1 + 3 + 6 + 6 + 10;
} // namespace ok::fs::ext4_detail::credits
