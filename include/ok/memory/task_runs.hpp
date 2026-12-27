#pragma once
#include "ok/memory/frames.hpp"

namespace ok::memory
{
// Direct-map runs have a separate page charge from native VM objects.
// The last frames stay available to kernel work and retirement.
class TaskRuns
{
public:
    using Trim = Status (*)();

    void set_trim(Trim trim)
    {
        trim_ = trim;
    }

    Status bind(FrameAllocator& frames, usize limit, usize reserve = 32)
    {
        if (frames_ || frames.page_size() != 4096 || !limit)
        {
            return Status::invalid_argument("invalid task run provider");
        }
        if (auto status = pages_.set_limit(limit); !status)
        {
            return status;
        }
        frames_ = &frames;
        reserve_ = reserve;
        return {};
    }

    Result<uptr> allocate_object_run(usize count, usize alignment, bool)
    {
        if (!frames_)
        {
            return Status::not_initialized("task storage unavailable");
        }
        auto run = frames_->allocate_contiguous(count, pages_, alignment, reserve_);
        if (!run && run.status().code() == StatusCode::no_memory && trim_)
        {
            // Never take an object pool lock under the frame lock.
            if (auto status = trim_(); !status)
            {
                return status;
            }
            run = frames_->allocate_contiguous(count, pages_, alignment, reserve_);
        }
        if (!run)
        {
            return run.status();
        }
        return run.value().address;
    }

    Status release_object_run(uptr base, usize count)
    {
        auto index = frames_->index_of(base);
        if (!index)
        {
            return index.status();
        }
        auto first = frames_->handle_at(index.value());
        if (!first || first.value().address != base)
        {
            return Status::fault("lost task run");
        }
        return frames_->release_contiguous(first.value(), count, pages_);
    }

    usize charged() const
    {
        return pages_.used();
    }

private:
    Trim trim_{};
    FrameAllocator* frames_{};
    ChargeAccount pages_{};
    usize reserve_{};
};
} // namespace ok::memory
