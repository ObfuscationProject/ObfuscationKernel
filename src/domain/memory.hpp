#pragma once

#include "network.hpp"
#include "ok/memory/frames.hpp"

#include <new>

namespace ok::domain
{
// The memory of one domain, taken when its worker starts and given back when the worker ends.
// Every run lies in the kernel's identity map, so its address is also its bus address.
class NetMemory final
{
public:
    explicit NetMemory(memory::FrameAllocator& frames)
        : frames_(frames)
    {
        auto* shared = take(NetStorage::shared_pages);
        auto* file = shared ? take(Program::pages) : nullptr;
        if (!file)
        {
            return;
        }
        auto* storage = ::new (static_cast<void*>(shared)) NetStorage{};
        storage->program.file = file;
        for (u8*& run : storage->heap)
        {
            run = take(heap_run_pages);
            if (!run)
            {
                return;
            }
        }
        storage_ = storage;
    }

    NetMemory(const NetMemory&) = delete;
    NetMemory& operator=(const NetMemory&) = delete;

    ~NetMemory()
    {
        while (count_)
        {
            const auto& run = runs_[--count_];
            static_cast<void>(frames_.release_contiguous(run.first, run.pages, charges_));
        }
    }

    // Null when there was not enough memory.
    [[nodiscard]] NetStorage* storage() const
    {
        return storage_;
    }

    // A device may still write here. Nobody gets these pages for the rest of the boot.
    void abandon()
    {
        count_ = 0;
    }

private:
    struct Run
    {
        memory::PhysicalFrame first;
        usize pages{};
    };

    // Leaves the last megabyte of a small machine to the kernel.
    static constexpr usize reserve = 256;

    u8* take(usize pages)
    {
        auto first = frames_.allocate_contiguous(pages, charges_, 0, reserve);
        if (!first)
        {
            return nullptr;
        }
        runs_[count_++] = {first.value(), pages};
        auto* bytes = reinterpret_cast<u8*>(first.value().address);
        __builtin_memset(bytes, 0, pages * LL_PAGE);
        return bytes;
    }

    memory::FrameAllocator& frames_;
    memory::ChargeAccount charges_{};
    std::array<Run, 2 + heap_runs> runs_{};
    usize count_{};
    NetStorage* storage_{};
};
} // namespace ok::domain
