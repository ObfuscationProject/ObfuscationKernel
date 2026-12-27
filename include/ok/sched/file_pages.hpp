#pragma once
#include "ok/user/native_page_pool.hpp"

#include <new>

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
} // namespace ok::sched
