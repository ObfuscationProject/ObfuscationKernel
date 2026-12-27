#include "hosted_race.hpp"
#include "ok/sched/process_jobs.hpp"

#include <barrier>
#include <cassert>
#include <cstdio>

using namespace ok;
using namespace ok::sched;

namespace
{
ProcessJobs jobs;
TaskTableLock table;

void capacity()
{
    static_assert(max_process_jobs == 64 && max_job_depth == 1);
    static_assert(sizeof(ProcessJobs) <= 6 * 1024);
    std::array<JobId, max_process_jobs> ids{};
    for (auto& id : ids)
    {
        auto result = jobs.create(1, false);
        assert(result);
        id = result.value();
    }
    assert(!jobs.create(1, false));
    for (auto id : ids)
    {
        jobs.close(id);
        jobs.unbind(id);
    }
}

void snapshot()
{
    const auto id = jobs.create(1, false).value();
    assert(!jobs.admit(2, 0, id) && !jobs.admit(1, id, id));
    for (u16 slot : {0, 7, 21, 1023})
    {
        jobs.attach(id, slot);
    }
    for (u32 signal = 0; signal <= 64; ++signal)
    {
        if (signal != 1 && signal != 9 && signal != 15)
        {
            assert(jobs.signal(1, id, signal, 73).code() == StatusCode::invalid_argument && !jobs.pending());
        }
    }
    assert(jobs.signal(1, id, 1, 73));
    assert(jobs.take()->slot == 1023);
    // Reuse both the cursor and the tail while the snapshot is active.
    assert(!jobs.depart(id, 21));
    jobs.attach(id, 21);
    assert(!jobs.depart(id, 0));
    jobs.attach(id, 0);
    assert(jobs.take()->slot == 7 && !jobs.pending() && !jobs.status(id).sending);
    assert(jobs.signal(1, id, 15, 73));
    for (u16 slot : {0, 21, 1023})
    {
        assert(!jobs.depart(id, slot) && jobs.pending());
    }
    jobs.attach(id, 0);
    assert(!jobs.depart(id, 7) && !jobs.pending() && !jobs.status(id).sending);
    assert(jobs.signal(1, id, 15, 73));
    jobs.close(id);
    assert(!jobs.admit(1, 0, id) && !jobs.signal(1, id, 1, 74));
    const auto delivery = jobs.take();
    assert(delivery && delivery->sender_pid == 1 && delivery->sender_uid == 73);
    assert(jobs.depart(id, 0));
    jobs.unbind(id);
}

void pressure()
{
    auto id = jobs.create(1, true).value();
    for (usize i = 0; i < 1000; ++i)
    {
        jobs.attach(id, i);
    }
    assert(jobs.signal(1, id, 15, 73) && !jobs.signal(1, id, 1, 73));
    assert(!jobs.depart(id, 9));
    jobs.attach(id, 9);
    usize sent = 0;
    while (auto target = jobs.take())
    {
        assert(target->slot != 9 && target->signal == 15);
        ++sent;
    }
    assert(sent == 999 && jobs.status(id).live == 1000);
    assert(jobs.signal(1, id, 1, 73) && jobs.signal(1, id, job_kill, 73));
    jobs.close(id);
    jobs.unbind(id);
    usize empty = 0;
    for (usize i = 0; i < 1000; ++i)
    {
        assert(!jobs.admit(2, id, 0));
        const auto target = jobs.take();
        assert(target && target->signal == job_kill);
        empty += jobs.depart(id, target->slot);
    }
    assert(!jobs.pending() && empty == 1);
}

void concurrent_publication()
{
    std::barrier phase(4);
    JobId id{};
    usize admitted{};
    test::race(
        4,
        [&](unsigned cpu)
        {
            for (usize round = 0; round < 10000; ++round)
            {
                if (cpu == 1)
                {
                    id = jobs.create(1, true).value();
                    jobs.attach(id, 0);
                    admitted = 1;
                }
                phase.arrive_and_wait();
                {
                    TaskTableLock::Guard guard(table);
                    if (cpu == 1)
                    {
                        if (round % 2)
                        {
                            jobs.close(id);
                        }
                        else
                        {
                            assert(jobs.signal(1, id, job_kill, 73));
                        }
                    }
                    else if (jobs.admit(2, id, 0))
                    {
                        jobs.attach(id, cpu);
                        ++admitted;
                    }
                }
                phase.arrive_and_wait();
                if (cpu == 1)
                {
                    assert(jobs.status(id).live == admitted && !jobs.admit(2, id, 0));
                    while (auto target = jobs.take())
                    {
                        assert(admitted && target->signal == job_kill);
                        --admitted;
                        assert(jobs.depart(id, target->slot) == !admitted);
                    }
                    assert(!admitted);
                    jobs.close(id);
                    jobs.unbind(id);
                }
            }
        }
    );
    assert(test::lock_violations() == 0 && test::lock_checks() == 0);
}
} // namespace

int main()
{
    capacity();
    snapshot();
    pressure();
    concurrent_publication();
    std::puts("PASS process jobs: capacity, flat snapshots, slot reuse, 10000 four-CPU publication races (host model)");
}
