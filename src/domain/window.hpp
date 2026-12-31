#pragma once

#include "ok/arch/direct.hpp"
#include "storage.hpp"

#include <span>

namespace ok::domain
{
// A gigabyte in a PCI domain's own translation. The one from LL_PCI_HEAP_BASE has heap,
// coherent memory and device registers. Encode(address, access) gives a leaf.
// Every entry into the domain drops all translations of the CPU, so a change
// needs no other flush, and a freed address may be used again at once.
template <u64 (*Encode)(u64, Access), u64 Branch, uptr Base = LL_PCI_HEAP_BASE>
class Window final
{
public:
    static constexpr uptr base = Base, size = uptr{1} << 30;

    void initialize(std::span<Table> tables)
    {
        __builtin_memset(static_cast<void*>(tables.data()), 0, tables.size_bytes());
        directory_ = tables.data();
        leaves_ = tables.subspan(1);
        used_ = 0;
        spare_ = nullptr;
        spares_ = 0;
    }

    // Another table for leaves, zeroed. It stays until the window is initialized again.
    void add(Table& table)
    {
        table.entries[0] = reinterpret_cast<uptr>(spare_);
        spare_ = &table;
        ++spares_;
    }

    [[nodiscard]] usize spares() const
    {
        return spares_;
    }

    // How many tables a mapping needs that are not there yet.
    [[nodiscard]] usize missing(uptr va, usize pages) const
    {
        usize count = 0;
        for (uptr at = va & ~uptr{0x1fffff}; at < va + pages * LL_PAGE; at += 0x200000)
        {
            count += !directory_->entries[(at >> 21) & 511];
        }
        return count;
    }

    // The entry for the level above.
    [[nodiscard]] u64 link() const
    {
        return arch::physical_address(directory_) | Branch;
    }

    bool map(uptr va, u64 address, usize pages, Access access)
    {
        if (!directory_ || va < base || ((va | address) & (LL_PAGE - 1))
            || (va - base) / LL_PAGE + pages > size / LL_PAGE)
        {
            return false;
        }
        for (usize i = 0; i < pages; ++i)
        {
            auto* leaf = find(va + i * LL_PAGE, true);
            if (!leaf || *leaf)
            {
                unmap(va, i);
                return false;
            }
            *leaf = Encode(address + i * LL_PAGE, access);
        }
        return true;
    }

    void unmap(uptr va, usize pages)
    {
        for (usize i = 0; i < pages; ++i)
        {
            if (auto* leaf = find(va + i * LL_PAGE, false))
            {
                *leaf = 0;
            }
        }
    }

    [[nodiscard]] u64 lookup(uptr va)
    {
        const auto* leaf = find(va, false);
        return leaf ? *leaf : 0;
    }

private:
    u64* find(uptr va, bool create)
    {
        auto& branch = directory_->entries[(va >> 21) & 511];
        if (!branch)
        {
            if (!create || (used_ == leaves_.size() && !spare_))
            {
                return nullptr;
            }
            auto* table = spare_;
            if (used_ < leaves_.size())
            {
                table = &leaves_[used_++];
            }
            else
            {
                spare_ = reinterpret_cast<Table*>(static_cast<uptr>(table->entries[0]));
                table->entries[0] = 0;
                --spares_;
            }
            branch = arch::physical_address(table) | Branch;
        }
        // The CPU may have marked the entry as accessed.
        const auto leaves = static_cast<uptr>(branch & ~u64{LL_PAGE - 1});
        return &arch::direct_pointer<Table>(leaves)->entries[(va >> 12) & 511];
    }

    Table* directory_{};
    std::span<Table> leaves_{};
    usize used_{};
    Table* spare_{};
    usize spares_{};
};

// Hands out page-aligned addresses of one range, with an unmapped page after each.
template <usize Slots>
class Addresses final
{
public:
    struct Piece
    {
        uptr address{};
        usize pages{};
        u8* memory{};
    };

    constexpr Addresses(uptr base, usize pages)
        : base_(base)
        , pages_(pages)
    {
    }

    Piece* take(usize pages)
    {
        Piece* slot{};
        for (auto& piece : pieces_)
        {
            if (!piece.pages)
            {
                slot = &piece;
                break;
            }
        }
        if (!slot || !pages || pages > pages_)
        {
            return nullptr;
        }
        uptr at = base_;
        for (bool moved = true; moved;)
        {
            moved = false;
            for (const auto& piece : pieces_)
            {
                if (piece.pages && at < piece.address + (piece.pages + 1) * LL_PAGE
                    && piece.address < at + (pages + 1) * LL_PAGE)
                {
                    at = piece.address + (piece.pages + 1) * LL_PAGE;
                    moved = true;
                }
            }
        }
        if ((at - base_) / LL_PAGE + pages > pages_)
        {
            return nullptr;
        }
        *slot = {at, pages, nullptr};
        return slot;
    }

    Piece* find(u64 address)
    {
        for (auto& piece : pieces_)
        {
            if (piece.pages && piece.address == address)
            {
                return &piece;
            }
        }
        return nullptr;
    }

private:
    uptr base_;
    usize pages_;
    std::array<Piece, Slots> pieces_{};
};
} // namespace ok::domain
