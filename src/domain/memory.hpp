#pragma once

#include "ok/arch/direct.hpp"
#include "ok/memory/frames.hpp"
#include "storage.hpp"

#include <new>

namespace ok::domain
{
// The memory of one domain, taken when its worker starts and given back when the worker ends.
// DMA limits are bus addresses. The frame allocator compares direct addresses.
template <class Backing>
class Memory final
{
public:
    Memory(memory::FrameAllocator& frames, usize heap_pages)
        : frames_(frames)
    {
        auto* shared = heap_pages <= Backing::heap_pages_limit ? take(Backing::shared_pages) : nullptr;
        auto* file = shared ? take(Backing::file_pages) : nullptr;
        if (!file)
        {
            return;
        }
        auto* storage = ::new (static_cast<void*>(shared)) Backing{};
        storage->program = {.file = file, .capacity = Backing::file_pages * LL_PAGE};
        storage->heap_base = Backing::heap_address;
        if (fill(*storage, heap_pages))
        {
            storage_ = storage;
        }
    }

    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    ~Memory()
    {
        for (auto& run : runs_)
        {
            drop(run);
        }
    }

    // Null when there was not enough memory.
    [[nodiscard]] Backing* storage() const
    {
        return storage_;
    }

    // A device may still write here. Nobody gets these pages for the rest of the boot.
    void abandon()
    {
        for (auto& run : runs_)
        {
            run = {};
        }
    }

    // Leaves everything whose bus address the device knew and takes another heap.
    bool renew()
    {
        const usize pages = storage_->heap_pages();
        for (usize i = 2; i < runs_.size(); ++i)
        {
            runs_[i] = {};
        }
        storage_->runs = 0;
        return fill(*storage_, pages);
    }

    // More contiguous pages, zeroed, that end at or below the last address, or null.
    u8* take(usize pages, u64 last = ~u64{0})
    {
        const u64 size = pages * LL_PAGE;
        Run* slot{};
        for (auto& run : runs_)
        {
            if (!run.pages)
            {
                slot = &run;
                break;
            }
        }
        if (!slot || !pages || size - 1 > last)
        {
            return nullptr;
        }
        const auto limit = last >= ~uptr{0} - arch::ram_base ? ~uptr{0} : static_cast<uptr>(last) + arch::ram_base;
        auto first = frames_.allocate_contiguous(pages, charges_, 0, reserve, limit - (size - 1));
        if (!first)
        {
            return nullptr;
        }
        *slot = {first.value(), pages};
        auto* bytes = reinterpret_cast<u8*>(first.value().address);
        __builtin_memset(bytes, 0, pages * LL_PAGE);
        return bytes;
    }

    // Gives back what a generation took for itself.
    void trim()
    {
        for (usize i = fixed_; i < runs_.size(); ++i)
        {
            drop(runs_[i]);
        }
    }

    void give(const u8* bytes)
    {
        for (auto& run : runs_)
        {
            if (run.first.address == reinterpret_cast<uptr>(bytes))
            {
                drop(run);
            }
        }
    }

private:
    struct Run
    {
        memory::PhysicalFrame first;
        usize pages{};
    };

    bool fill(Backing& storage, usize heap_pages)
    {
        while (storage.heap_pages() < heap_pages)
        {
            auto* run = take(heap_run_pages);
            if (!run)
            {
                return false;
            }
            storage.heap[storage.runs] = run;
            if constexpr (requires { storage.bus; })
            {
                storage.bus[storage.runs] = arch::physical_address(run);
            }
            ++storage.runs;
        }
        fixed_ = 2 + storage.runs;
        return true;
    }

    void drop(Run& run)
    {
        if (run.pages)
        {
            static_cast<void>(frames_.release_contiguous(run.first, run.pages, charges_));
        }
        run = {};
    }

    // Leaves the last megabyte of a small machine to the kernel.
    static constexpr usize reserve = 256;

    memory::FrameAllocator& frames_;
    memory::ChargeAccount charges_{};
    // The two fixed runs, the heap and up to 128 pieces of coherent memory.
    std::array<Run, 2 + 128 + 128> runs_{};
    usize fixed_{};
    Backing* storage_{};
};
} // namespace ok::domain
