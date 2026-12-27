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
    std::array<JobId, max_process_jobs> ids{};
    for (auto& id : ids)
    {
        auto result = jobs.create(1, 0, false);
        assert(result);
        id = result.value();
    }
    assert(!jobs.create(1, 0, false));
    for (auto id : ids)
    {
        jobs.close(id);
        jobs.unbind(id);
    }
    JobId parent{};
    for (usize i = 0; i < max_job_depth; ++i)
    {
        auto result = jobs.create(i + 1, parent, true);
        assert(result && jobs.admit(i + 1, parent, result.value()));
        parent = ids[i] = result.value();
        jobs.attach(parent, i);
    }
    assert(!jobs.create(9, parent, false));
    assert(!jobs.admit(1, 0, parent));
    assert(!jobs.admit(2, 0, ids[0]));
    jobs.close(ids[0]);
    assert(!jobs.admit(10, parent, 0));
    for (usize i = 0; i < max_job_depth; ++i)
    {
        const auto target = jobs.take();
        assert(target && target->slot == i && target->signal == job_kill);
        jobs.depart(ids[i], i, [](JobId) {});
        jobs.close(ids[i]);
        jobs.unbind(ids[i]);
    }
    assert(!jobs.pending());
}

void pressure()
{
    auto id = jobs.create(1, 0, true).value();
    for (usize i = 0; i < 1000; ++i)
    {
        jobs.attach(id, i);
    }
    assert(jobs.signal(1, id, 15) && !jobs.signal(1, id, 1));
    jobs.depart(id, 9, [](JobId) { std::abort(); });
    jobs.attach(id, 9);
    usize sent = 0;
    while (auto target = jobs.take())
    {
        assert(target->slot != 9 && target->signal == 15);
        ++sent;
    }
    assert(sent == 999 && jobs.status(id).live == 1000);
    assert(jobs.signal(1, id, 1) && jobs.signal(1, id, job_kill));
    jobs.close(id);
    jobs.unbind(id);
    usize empty = 0;
    for (usize i = 0; i < 1000; ++i)
    {
        assert(!jobs.admit(2, id, 0));
        const auto target = jobs.take();
        assert(target && target->slot == i && target->signal == job_kill);
        jobs.depart(id, i, [&](JobId name) { empty += name == id; });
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
                    id = jobs.create(1, 0, true).value();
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
                            assert(jobs.signal(1, id, job_kill));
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
                        jobs.depart(id, target->slot, [](JobId) {});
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
    pressure();
    concurrent_publication();
    std::puts("PASS process jobs: capacity, snapshots, nesting, 10000 four-CPU publication races (host model)");
}
