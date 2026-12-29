#pragma once

#include "ok/memory/slab.hpp"

#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
#include <cstdlib>
#endif

namespace ok::memory
{
// The owning diagnostic device serializes allocation and release. Only the
// hosted synthetic map lacks dereferenceable frames.
template <usize Bytes, usize Count>
class DiagnosticBuffers
{
    static constexpr usize charge = (Bytes + 4095) & ~usize{4095};
    static_assert(Bytes > SlabAllocator::large_threshold && charge >= Bytes && Count <= ~usize{0} / charge);

public:
    Status bind_storage(SlabAllocator& slab)
    {
        if (slab_ || bytes_.used() || !slab.initialized())
        {
            return Status::invalid_argument("invalid diagnostic storage binding");
        }
        slab_ = &slab;
        return {};
    }

protected:
    Result<void*> allocate_buffer()
    {
        if (slab_)
        {
            return slab_->allocate(Bytes, bytes_);
        }
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
        if (auto status = bytes_.charge(charge); !status)
        {
            return status;
        }
        if (auto* buffer = std::calloc(1, Bytes))
        {
            return buffer;
        }
        static_cast<void>(bytes_.uncharge(charge));
#endif
        return Status::no_memory("diagnostic buffer unavailable");
    }

    Status release_buffer(void* buffer)
    {
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
        if (!slab_)
        {
            std::free(buffer);
            static_cast<void>(bytes_.uncharge(charge));
            return {};
        }
#endif
        return slab_->release(buffer, Bytes, bytes_);
    }

private:
    SlabAllocator* slab_{};
    ChargeAccount bytes_{charge * Count};
};
} // namespace ok::memory
