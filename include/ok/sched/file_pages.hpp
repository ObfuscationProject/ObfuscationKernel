#pragma once
#include "ok/user/native_page_pool.hpp"

#include <new>
#include <utility>

namespace ok::sched
{
using FilePages = user::native::NativePagePool;

// One object frame. Standalone hosted schedulers can run without a boot pool.
template <class T>
T* acquire_file_page(FilePages* pool)
{
    static_assert(sizeof(T) <= FilePages::page_size && alignof(T) <= FilePages::page_size);
    if (pool)
    {
        auto run = pool->allocate_object_run(1, FilePages::page_size, false);
        return run ? ::new (reinterpret_cast<void*>(run.value())) T{} : nullptr;
    }
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    return new (std::nothrow) T{};
#else
    return nullptr;
#endif
}

template <class T>
void release_file_page(FilePages* pool, T* page)
{
    if (!page)
    {
        return;
    }
    if (pool)
    {
        const auto address = reinterpret_cast<uptr>(page);
        page->~T();
        if (!pool->release_object_run(address, 1))
        {
            static_cast<void>(pool->quarantine_object_run(address, 1));
        }
    }
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    else
    {
        delete page;
    }
#endif
}

// Small requests stay inline. Extra pages belong to the operation and unwind
// with it, including a partially admitted request.
template <class T, usize Capacity, usize Local>
class FileBuffer final : private NonCopyable
{
    static constexpr usize width = FilePages::page_size / sizeof(T);
    using Page = std::array<T, width>;
    std::array<T, Local> local_{};
    std::array<Page*, (Capacity - Local + width - 1) / width> pages_{};
    FilePages* pool_{};
    usize allocated_{};

    void take(FileBuffer& other)
    {
        local_ = other.local_;
        pages_ = other.pages_;
        pool_ = other.pool_;
        allocated_ = std::exchange(other.allocated_, 0);
    }

    void release()
    {
        while (allocated_)
        {
            release_file_page(pool_, pages_[--allocated_]);
        }
    }

public:
    FileBuffer() = default;

    FileBuffer(FileBuffer&& other) noexcept
    {
        take(other);
    }

    FileBuffer& operator=(FileBuffer&& other) noexcept
    {
        if (this != &other)
        {
            release();
            take(other);
        }
        return *this;
    }

    ~FileBuffer()
    {
        release();
    }

    bool ensure(FilePages* pool, usize count)
    {
        if (count > Capacity)
        {
            return false;
        }
        while (Local + allocated_ * width < count)
        {
            auto* page = acquire_file_page<Page>(pool);
            if (!page)
            {
                return false;
            }
            pool_ = pool;
            pages_[allocated_++] = page;
        }
        return true;
    }

    void trim(usize count)
    {
        while (allocated_ && Local + (allocated_ - 1) * width >= count)
        {
            release_file_page(pool_, pages_[--allocated_]);
            pages_[allocated_] = nullptr;
        }
    }

    T& operator[](usize index)
    {
        return index < Local ? local_[index] : (*pages_[(index - Local) / width])[(index - Local) % width];
    }

    const T& operator[](usize index) const
    {
        return const_cast<FileBuffer&>(*this)[index];
    }
};
} // namespace ok::sched
