#pragma once

#include "ok/sched/task_table.hpp"
#include "ok/uapi/job_control.h"
#include "ok/uapi/signal.h"

namespace ok::sched
{
// Zero means no job.
using JobId = u16;
inline constexpr usize max_process_jobs = 64;
inline constexpr usize max_job_depth = 1;
inline constexpr usize job_signal_budget = 8;
inline constexpr u8 job_kill = OK_SIGKILL;

[[nodiscard]] constexpr bool job_signal_supported(u64 signal)
{
    return signal == OK_SIGHUP || signal == OK_SIGTERM || signal == job_kill;
}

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
    struct Links
    {
        u16 previous, next;
    };

    struct Job
    {
        ProcessId owner{};
        u32 sender_uid{};
        u16 head{invalid_process_slot}, cursor{invalid_process_slot};
        u16 live{};
        u8 signal{};
        bool kill_on_close{}, bound{}, closed{};
    };

    std::array<Links, max_processes> links_{};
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

    void advance(usize index)
    {
        auto& cursor = jobs_[index].cursor;
        cursor = links_[cursor].next;
        if (cursor == invalid_process_slot)
        {
            ready_.set(index, false);
        }
    }

    void post(JobId id, u8 signal)
    {
        auto& job = jobs_[id - 1];
        job.signal = signal;
        // Later births go ahead of the cursor and miss this broadcast.
        job.cursor = job.head;
        ready_.set(id - 1, job.live != 0);
    }

public:
    struct Delivery
    {
        usize slot;
        u8 signal;
        u32 sender_pid, sender_uid;
    };

    Result<JobId> create(ProcessId owner, bool kill_on_close)
    {
        const auto index = occupied_.next_free(0);
        if (!index)
        {
            return Status::would_block("job table full");
        }
        occupied_.reserve(*index, true);
        jobs_[*index] = Job{.owner = owner, .kill_on_close = kill_on_close, .bound = true};
        return static_cast<JobId>(*index + 1);
    }

    // Validate before the fallible child link, then attach before the runnable publication.
    Status admit(ProcessId owner, JobId inherited, JobId selected) const
    {
        if (selected && (inherited || jobs_[selected - 1].closed || jobs_[selected - 1].owner != owner))
        {
            return Status::bad_descriptor("job belongs to another creator");
        }
        const auto id = selected ? selected : inherited;
        if (id && jobs_[id - 1].signal == job_kill)
        {
            return Status::denied("job has been killed");
        }
        return {};
    }

    void attach(JobId id, u16 slot)
    {
        auto& job = jobs_[id - 1];
        links_[slot] = {invalid_process_slot, job.head};
        if (job.head != invalid_process_slot)
        {
            links_[job.head].previous = slot;
        }
        job.head = slot;
        ++job.live;
    }

    // Returns true on the transition to empty.
    [[nodiscard]] bool depart(JobId id, u16 slot)
    {
        auto& job = jobs_[id - 1];
        const auto [previous, next] = links_[slot];
        if (job.cursor == slot)
        {
            advance(id - 1);
        }
        if (previous == invalid_process_slot)
        {
            job.head = next;
        }
        else
        {
            links_[previous].next = next;
        }
        if (next != invalid_process_slot)
        {
            links_[next].previous = previous;
        }
        --job.live;
        reclaim(id);
        return !job.live;
    }

    JobStatus status(JobId id) const
    {
        const auto& job = jobs_[id - 1];
        return {job.live, job.signal == job_kill, job.kill_on_close, job.cursor != invalid_process_slot};
    }

    Status signal(ProcessId owner, JobId id, u32 signal, u32 uid)
    {
        if (!id || jobs_[id - 1].closed || jobs_[id - 1].owner != owner)
        {
            return Status::bad_descriptor("not a job control descriptor");
        }
        if (!job_signal_supported(signal))
        {
            return Status::invalid_argument("expected HUP, TERM or KILL");
        }
        auto& job = jobs_[id - 1];
        if (job.signal == job_kill)
        {
            return signal == job_kill ? Status{} : Status::denied("job has been killed");
        }
        if (signal != job_kill && job.cursor != invalid_process_slot)
        {
            return Status::busy("another job signal is in progress");
        }
        job.sender_uid = uid;
        post(id, static_cast<u8>(signal));
        return {};
    }

    // A poll pin keeps the name valid, never the right to control the job.
    void close(JobId id)
    {
        auto& job = jobs_[id - 1];
        // An accepted broadcast keeps its sender after the last close.
        job.closed = true;
        if (job.kill_on_close && job.signal != job_kill)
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
        const auto slot = job.cursor;
        advance(index);
        return Delivery{slot, job.signal, static_cast<u32>(job.owner), job.sender_uid};
    }
};
} // namespace ok::sched
