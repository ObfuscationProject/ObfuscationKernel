#pragma once

#include "ok/sched/task_table.hpp"

namespace ok::sched
{
// Zero means no enclosing job. A live member holds its whole ancestor chain.
using JobId = u16;
inline constexpr usize max_process_jobs = 512;
inline constexpr usize max_job_depth = 8;
inline constexpr usize job_signal_budget = 8;
inline constexpr u8 job_kill = 9;

struct JobStatus
{
    u32 live{};
    bool sealed{};
    bool kill_on_close{};
    bool sending{};
};

// Serialized by task_table, including the publication of a new process slot.
// Only the idle hint is sampled without it.
class ProcessJobs
{
    struct Members
    {
        std::array<u32, max_processes / 32> words{};
        u32 summary{};

        void set(usize slot, bool present)
        {
            const auto i = slot / 32;
            const auto bit = u32{1} << (slot % 32);
            words[i] = present ? words[i] | bit : words[i] & ~bit;
            summary = words[i] ? summary | (u32{1} << i) : summary & ~(u32{1} << i);
        }

        usize first() const
        {
            const auto i = *SlotIndices{summary};
            return i * 32 + *SlotIndices{words[i]};
        }
    };

    struct Job
    {
        Members members{}, targets{};
        ProcessId owner{};
        JobId parent{};
        u16 live{};
        u8 depth{}, signal{};
        bool sealed{}, kill_on_close{}, bound{};
    };

    std::array<Job, max_process_jobs> jobs_{};
    TaskBits<max_process_jobs> occupied_{}, ready_{};
    usize cursor_{};

    void reclaim(JobId id)
    {
        auto& job = jobs_[id - 1];
        if (!job.bound && !job.live)
        {
            occupied_.reserve(id - 1, false);
        }
    }

    void post(JobId id, u8 signal)
    {
        auto& job = jobs_[id - 1];
        job.sealed = signal == job_kill;
        job.signal = signal;
        job.targets = job.members;
        ready_.set(id - 1, job.targets.summary != 0);
    }

public:
    struct Delivery
    {
        usize slot;
        u8 signal;
    };

    Result<JobId> create(ProcessId owner, JobId parent, bool kill_on_close)
    {
        const usize depth = parent ? jobs_[parent - 1].depth : 0;
        if (depth >= max_job_depth)
        {
            return Status::would_block("job nesting limit reached");
        }
        const auto index = occupied_.next_free(0);
        if (!index)
        {
            return Status::would_block("job table full");
        }
        occupied_.reserve(*index, true);
        jobs_[*index] =
            Job{.owner = owner,
                .parent = parent,
                .depth = static_cast<u8>(depth + 1),
                .kill_on_close = kill_on_close,
                .bound = true};
        return static_cast<JobId>(*index + 1);
    }

    // Validate before the fallible child link, then attach before the runnable publication.
    Status admit(ProcessId owner, JobId inherited, JobId selected) const
    {
        if (selected && (jobs_[selected - 1].owner != owner || jobs_[selected - 1].parent != inherited))
        {
            return Status::bad_descriptor("job belongs to another creator");
        }
        for (auto id = selected ? selected : inherited; id; id = jobs_[id - 1].parent)
        {
            if (jobs_[id - 1].sealed)
            {
                return Status::denied("job has been killed");
            }
        }
        return {};
    }

    void attach(JobId id, usize slot)
    {
        for (; id; id = jobs_[id - 1].parent)
        {
            auto& job = jobs_[id - 1];
            job.members.set(slot, true);
            ++job.live;
        }
    }

    template <typename Empty>
    void depart(JobId id, usize slot, Empty empty)
    {
        while (id)
        {
            auto& job = jobs_[id - 1];
            const auto parent = job.parent;
            job.members.set(slot, false);
            if (job.targets.summary)
            {
                // Never deliver an old snapshot to the next occupant of a slot.
                job.targets.set(slot, false);
                if (!job.targets.summary)
                {
                    ready_.set(id - 1, false);
                }
            }
            if (!--job.live)
            {
                empty(id);
                reclaim(id);
            }
            id = parent;
        }
    }

    JobStatus status(JobId id) const
    {
        const auto& job = jobs_[id - 1];
        return {job.live, job.sealed, job.kill_on_close, job.targets.summary != 0};
    }

    Status signal(ProcessId owner, JobId id, u32 signal)
    {
        if (!id || jobs_[id - 1].owner != owner)
        {
            return Status::bad_descriptor("not a job control descriptor");
        }
        if (!signal || signal > 31)
        {
            return Status::invalid_argument("expected a standard signal");
        }
        auto& job = jobs_[id - 1];
        if (job.sealed)
        {
            return signal == job_kill ? Status{} : Status::denied("job has been killed");
        }
        if (signal != job_kill && job.targets.summary)
        {
            return Status::busy("another job signal is in progress");
        }
        post(id, static_cast<u8>(signal));
        return {};
    }

    // A poll pin keeps the name valid, never the right to control the job.
    void close(JobId id)
    {
        auto& job = jobs_[id - 1];
        job.owner = 0;
        if (job.kill_on_close && !job.sealed)
        {
            post(id, job_kill);
        }
    }

    void unbind(JobId id)
    {
        jobs_[id - 1].bound = false;
        reclaim(id);
    }

    bool pending() const
    {
        const auto work = ready_.indices();
        return work != work.end();
    }

    std::optional<Delivery> take()
    {
        auto available = ready_.indices().from(cursor_);
        if (available == available.end())
        {
            available = ready_.indices();
            if (available == available.end())
            {
                return {};
            }
        }
        const usize index = *available;
        cursor_ = index + 1;
        auto& job = jobs_[index];
        const auto slot = job.targets.first();
        job.targets.set(slot, false);
        if (!job.targets.summary)
        {
            ready_.set(index, false);
        }
        return Delivery{slot, job.signal};
    }
};
} // namespace ok::sched
