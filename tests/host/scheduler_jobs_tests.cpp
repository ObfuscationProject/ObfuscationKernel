// Actual scheduler transitions on hosted CPU locks. No trap or IPI execution.
#include "hosted_race.hpp"
#include "ok/sched/scheduler.hpp"

#include <algorithm>
#include <barrier>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace ok;
using namespace ok::sched;

namespace
{
Scheduler scheduler;
const auto context = arch::configured_arch_operations().make_user_context({0x400000, 0x800000});
ProcessId owner;

ProcessId spawn(ProcessId parent, i32 fd)
{
    auto control = scheduler.pin_descriptor(scheduler.find(parent)->resources(), fd, true);
    auto child = scheduler.fork_process(parent, false);
    assert(child && !scheduler.find(child.value()));
    assert(scheduler.publish_fork(parent, child.value(), &control));
    assert(!scheduler.find(child.value())->fd_table().contains(fd));
    return child.value();
}

void retire(ProcessId pid)
{
    assert(scheduler.exit_process(pid, 0) && scheduler.reap_process(pid));
}

void failures()
{
    auto& resources = scheduler.find(owner)->resources();
    const auto before = scheduler.open_tables_usage().descriptions.used;
    auto& creator = *scheduler.find(owner);
    creator.set_credentials({.uid = 0, .euid = user::default_user_uid});
    assert(scheduler.create_job(owner, true).status().code() == StatusCode::denied);
    assert(!resources.prepared_descriptor_operations && scheduler.open_tables_usage().descriptions.used == before);
    creator.set_credentials({.uid = user::default_user_uid, .euid = user::default_user_uid - 1});
    auto service = scheduler.create_job(owner, false);
    assert(service && scheduler.close_descriptor(resources, service.value()));
    creator.set_credentials(user::root_credentials());

    auto& limit = resources.limits.open_files.current;
    const auto saved = limit;
    limit = 0;
    assert(scheduler.create_job(owner, true).status().code() == StatusCode::process_file_limit);
    limit = saved;
    assert(scheduler.open_tables_usage().descriptions.used == before);
    std::vector<u16> reserved;
    while (auto description = scheduler.allocate_description({}))
    {
        reserved.push_back(description.value());
    }
    assert(scheduler.create_job(owner, true).status().code() == StatusCode::system_file_limit);
    for (auto id : reserved)
    {
        scheduler.discard_description(id);
    }
    assert(!resources.prepared_descriptor_operations);
    assert(scheduler.open_tables_usage().descriptions.used == before);

    // Each controller is gone, but its member still holds the job.
    std::array<ProcessId, max_process_jobs> children{};
    for (auto& child : children)
    {
        auto fd = scheduler.create_job(owner, false);
        assert(fd);
        child = spawn(owner, fd.value());
        assert(scheduler.close_descriptor(resources, fd.value()));
    }
    assert(scheduler.create_job(owner, true).status().code() == StatusCode::would_block);
    assert(!resources.prepared_descriptor_operations && scheduler.open_tables_usage().descriptions.used == before);
    for (auto child : children)
    {
        retire(child);
    }
    auto fd = scheduler.create_job(owner, true);
    assert(fd);
    scheduler.set_process_fields([](uptr, usize) { return Status::no_memory("injected process row failure"); });
    assert(scheduler.fork_process(owner, false).status().code() == StatusCode::no_memory);
    scheduler.set_process_fields(nullptr);
    assert(scheduler.process_count() == 1 && scheduler.job_status(owner, fd.value()).value().live == 0);
    auto id = scheduler.fork_process(owner, false).value();
    assert(scheduler.discard_fork(owner, id));
    assert(scheduler.job_status(owner, fd.value()).value().live == 0);
    assert(scheduler.close_descriptor(resources, fd.value()));
}

void lifetime()
{
    auto& resources = scheduler.find(owner)->resources();
    auto fd = scheduler.create_job(owner, true).value();
    auto pin = scheduler.pin_descriptor(resources, fd, true);
    assert(pin && resources.files.entry(fd)->close_on_exec);
    auto leader = spawn(owner, fd);
    auto& other = scheduler.find(leader)->resources();
    assert(!scheduler.install_descriptor(other, fd, pin.id()));
    assert(!scheduler.signal_job(leader, fd, 9));
    assert(scheduler.create_job(leader, false).status().code() == StatusCode::denied);
    auto child = scheduler.fork_process(leader).value();
    auto descendant = scheduler.fork_process(child).value();
    assert(scheduler.job_status(owner, fd).value().live == 3);
    assert(scheduler.create_session(child));
    assert(scheduler.set_process_group(descendant, 0, 0));
    assert(scheduler.replace_image(child, context, {}));
    retire(leader);
    assert(scheduler.stop_process(descendant, 19));
    assert(scheduler.job_status(owner, fd).value().live == 2);

    assert(scheduler.install_descriptor(resources, 44, pin.id()));
    assert(scheduler.close_descriptor(resources, fd));
    assert(!scheduler.job_work_pending());
    assert(scheduler.install_descriptor(resources, 44, 1));
    assert(scheduler.job_work_pending() && !scheduler.fork_process(child));
    assert(!scheduler.install_descriptor(resources, fd, pin.id()));
    assert(scheduler.job_status(*pin.get()).sealed);
    assert(scheduler.close_descriptor(resources, 44));
    usize killed{};
    while (auto next = scheduler.take_job_signal())
    {
        assert(next->signal == 9 && (next->pid == descendant || next->pid == child));
        assert(scheduler.terminate_process(next->pid, next->signal));
        ++killed;
    }
    assert(killed == 2 && !scheduler.job_status(*pin.get()).live);
    assert(scheduler.reap_process(descendant) && scheduler.reap_process(child));
    assert(pin.reset());

    // An old launch pin cannot reuse the number of a newly opened job.
    fd = scheduler.create_job(owner, false).value();
    auto previous = scheduler.pin_descriptor(resources, fd, true);
    auto running = spawn(owner, fd);
    auto staged = scheduler.fork_process(owner, false).value();
    assert(scheduler.close_descriptor(resources, fd));
    assert(scheduler.create_job(owner, true).value() == fd);
    assert(!scheduler.publish_fork(owner, staged, &previous) && scheduler.discard_fork(owner, staged));
    auto orphan = scheduler.fork_process(running).value();
    assert(!scheduler.job_work_pending() && scheduler.job_status(*previous.get()).live == 2);
    assert(!scheduler.job_status(owner, fd).value().live && scheduler.close_descriptor(resources, fd));
    retire(running);
    retire(orphan);
    assert(previous.reset());

    for (bool crash : {false, true})
    {
        auto controller = scheduler.fork_process(owner).value();
        auto& files = scheduler.find(controller)->resources();
        fd = scheduler.create_job(controller, true).value();
        auto child = spawn(controller, fd);
        assert(files.files.set_close_on_exec(fd, false));
        if (crash)
        {
            retire(controller);
        }
        else
        {
            assert(scheduler.replace_image(controller, context, {}));
            assert(!files.files.contains(fd));
            retire(controller);
        }
        auto signal = scheduler.take_job_signal();
        assert(signal && signal->pid == child && signal->signal == 9);
        retire(child);
    }
}

void large_job()
{
    auto& resources = scheduler.find(owner)->resources();
    const auto fd = scheduler.create_job(owner, true).value();
    for (usize i = 0; i < 1000; ++i)
    {
        const auto pid = spawn(owner, fd);
        assert(scheduler.stop_process(pid, 19));
    }
    assert(scheduler.signal_job(owner, fd, job_kill));
    for (usize live = 1000; live; --live)
    {
        assert(scheduler.job_status(owner, fd).value().live == live);
        const auto target = scheduler.take_job_signal();
        assert(target && target->signal == job_kill);
        assert(scheduler.terminate_process(target->pid, job_kill));
        assert(scheduler.reap_process(target->pid));
    }
    assert(!scheduler.job_work_pending() && !scheduler.job_status(owner, fd).value().live);
    assert(scheduler.close_descriptor(resources, fd));
}

void reference()
{
    struct Member
    {
        ProcessId pid;
        bool zombie{}, stopped{};
    };

    test::Sequence random{0x721a};
    auto& resources = scheduler.find(owner)->resources();
    for (usize steps = 0; steps < 25600;)
    {
        auto fd = scheduler.create_job(owner, true).value();
        auto pin = scheduler.pin_descriptor(resources, fd, true);
        std::vector<Member> model{{spawn(owner, fd)}};
        bool sealed{}, closed{};
        auto kill_one = [&](auto target)
        {
            auto i = std::find_if(model.begin(), model.end(), [&](auto m) { return m.pid == target.pid; });
            assert(i != model.end() && !i->zombie && target.signal == job_kill);
            assert(!scheduler.fork_process(i->pid));
            assert(scheduler.terminate_process(i->pid, job_kill));
            i->zombie = true;
        };
        for (usize step = 0; step < 128 && steps < 25600 && !model.empty(); ++step)
        {
            ++steps;
            smp::ScopedHostedCpu cpu(random.next() % 4);
            const usize index = random.next() % model.size();
            auto& member = model[index];
            const auto pid = member.pid;
            if (!closed && random.next() % 32 == 0)
            {
                assert(scheduler.close_descriptor_range(resources, fd, fd));
                sealed = closed = true;
            }
            else if (!sealed && random.next() % 32 == 0)
            {
                assert(scheduler.signal_job(owner, fd, job_kill));
                sealed = true;
            }
            else if (sealed && random.next() % 3 == 0 && scheduler.job_work_pending())
            {
                kill_one(scheduler.take_job_signal().value());
            }
            else if (member.zombie)
            {
                assert(scheduler.reap_process(pid));
                model.erase(model.begin() + index);
                if (model.empty() && !sealed)
                {
                    model.push_back({spawn(owner, fd)});
                }
            }
            else
            {
                switch (random.next() % 10)
                {
                    case 0:
                    case 1:
                    case 2:
                        if (sealed)
                        {
                            assert(!scheduler.fork_process(pid));
                        }
                        else
                        {
                            model.push_back({scheduler.fork_process(pid).value()});
                        }
                        break;
                    case 3:
                    case 4:
                        assert(scheduler.exit_process(pid, 1));
                        member.zombie = true;
                        break;
                    case 5:
                        assert(scheduler.replace_image(pid, context, {}));
                        break;
                    case 6:
                        static_cast<void>(scheduler.create_session(pid));
                        break;
                    case 7:
                        assert(scheduler.stop_process(pid, 19));
                        member.stopped = true;
                        break;
                    case 8:
                        assert(scheduler.continue_process(pid) == member.stopped);
                        member.stopped = false;
                        break;
                    default:
                        auto credentials = scheduler.find(pid)->credentials();
                        credentials.uid = random.next();
                        scheduler.find(pid)->set_credentials(credentials);
                }
            }
            const auto live = std::count_if(model.begin(), model.end(), [](auto m) { return !m.zombie; });
            const auto state = scheduler.job_status(*pin.get());
            assert(state.live == live && state.sealed == sealed && state.sending == (sealed && live != 0));
        }
        if (!closed)
        {
            assert(scheduler.close_descriptor_range(resources, fd, fd));
        }
        while (auto target = scheduler.take_job_signal())
        {
            kill_one(*target);
        }
        assert(!scheduler.job_status(*pin.get()).live);
        for (auto m : model)
        {
            assert(m.zombie && scheduler.reap_process(m.pid));
        }
    }
}

void publication_race()
{
    auto& resources = scheduler.find(owner)->resources();
    std::barrier phase(2);
    ProcessId parent{}, child{};
    i32 fd{};
    usize wins{};
    test::race(
        2,
        [&](unsigned cpu)
        {
            for (usize round = 0; round < 2000; ++round)
            {
                if (cpu == 1)
                {
                    fd = scheduler.create_job(owner, true).value();
                    parent = spawn(owner, fd);
                    child = scheduler.fork_process(parent, false).value();
                }
                phase.arrive_and_wait();
                // Force both boundary orders before racing without a prescribed winner.
                const bool first = (round == 0) == (cpu == 1);
                if (round < 2 && !first)
                {
                    phase.arrive_and_wait();
                }
                if (cpu == 1)
                {
                    if (round % 2)
                    {
                        std::this_thread::yield();
                    }
                    const auto status = scheduler.publish_fork(parent, child);
                    if (!status)
                    {
                        assert(status.code() == StatusCode::denied && scheduler.discard_fork(parent, child));
                    }
                }
                else
                {
                    if (!(round % 2))
                    {
                        std::this_thread::yield();
                    }
                    assert(scheduler.signal_job(owner, fd, job_kill));
                }
                if (round < 2 && first)
                {
                    phase.arrive_and_wait();
                }
                phase.arrive_and_wait();
                if (cpu == 1)
                {
                    const bool published = scheduler.find(child);
                    wins += published;
                    bool saw_parent{}, saw_child{};
                    while (auto delivery = scheduler.take_job_signal())
                    {
                        assert(delivery->signal == job_kill);
                        saw_child |= delivery->pid == child;
                        saw_parent |= delivery->pid == parent;
                    }
                    assert(saw_parent && saw_child == published);
                    if (published)
                    {
                        retire(child);
                    }
                    retire(parent);
                    assert(scheduler.close_descriptor(resources, fd));
                }
            }
        }
    );
    assert(wins && wins < 2000);
    std::printf("PASS scheduled jobs: 25600 random steps, 2000 races (%zu published), allocation rollback\n", wins);
}
} // namespace

int main()
{
    assert(scheduler.configure_cpus(4) && scheduler.set_online_cpus(15));
    owner = scheduler.create_user_process("controller", context).value();
    assert(scheduler.set_runnable(owner));
    failures();
    lifetime();
    large_job();
    reference();
    publication_race();
    assert(test::lock_violations() == 0 && test::lock_checks() == 0);
    assert(scheduler.process_count() == 1 && !scheduler.job_work_pending());
}
