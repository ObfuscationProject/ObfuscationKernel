// Included in vm.cpp. The caller holds one mm, never the frame or cache lock.
namespace
{
constinit PackedPages packed_pages{};

Status restore_sample(sched::ProcessResources& resources, usize index)
{
    auto& pages = resources.native_pages;
    auto& page = pages[index];
    const auto old = page;
    settle_access(page, page.sampled_access, exclusive_frame(page_pool, page.physical_address));
    if (auto status = pages.publish_slice(resources.native_space, index, {&old, 1}, {}); !status)
    {
        return status;
    }
    resources.mm.translations_changed();
    return {};
}

Result<usize> restore_block(sched::ProcessResources& resources, usize index)
{
    auto& pages = resources.native_pages;
    auto& page = pages[index];
    const auto old = page;
    auto frame = page_pool.allocate_frame();
    if (!frame)
    {
        if (frame.status().code() != StatusCode::no_memory)
        {
            return frame.status();
        }
        auto single = packed_pages.take_last(page_pool, old.block_id);
        if (!single)
        {
            return single.status();
        }
        // A rejected publication must now retain the resident, inaccessible page.
        auto resident = old;
        resident.sampled_access = intended_access(old);
        resident.deferred = 0;
        resident.block_id = 0;
        resident.physical_address = single.value().address;
        if (auto status = pages.replace(index, resident, single.value()); !status)
        {
            runtime_failure = status;
            return status;
        }
        ++page_pool.backing()->counters.restored;
        if (auto status = restore_sample(resources, index); !status)
        {
            return status;
        }
        return usize{1};
    }
    auto status = packed_pages.read(old.block_id, frame.value());
    if (status)
    {
        page.physical_address = frame.value().address;
        page.block_id = 0;
        page.deferred = 0;
        settle_access(page, intended_access(old), true);
        status = pages.publish_slice(resources.native_space, index, {&old, 1}, {&frame.value(), 1});
    }
    if (!status)
    {
        if (auto released = page_pool.release_reference(frame.value()); !released)
        {
            runtime_failure = released;
        }
        return status;
    }
    resources.mm.translations_changed();
    if (auto released = packed_pages.drop(page_pool, old.block_id); !released)
    {
        runtime_failure = released;
    }
    if (old.block_id)
    {
        ++page_pool.backing()->counters.restored;
    }
    return usize{1};
}

// WAIT compares under its bucket. Once the leaf is absent, a new waiter
// must resolve under mm. A requeue to a private key already holds mm.
bool waited_page(uptr address)
{
    for (u32 i = 0; i < futex_bucket_count; ++i)
    {
        const FutexBucketTable::Guard guard{futex_buckets, i};
        for (auto* wait = futex_buckets[i].head; wait; wait = wait->bucket_next)
        {
            if (!wait->key.shared && wait->key.address - address < hw::page_size)
            {
                return true;
            }
        }
    }
    return false;
}

bool age_page(sched::ProcessResources& resources, usize index)
{
    auto& pages = resources.native_pages;
    auto& page = pages[index];
    if (!page.private_anonymous || page.image || page.shm || page.attribute || page.locked || page.deferred
        || page.copy_on_write || !(intended_access(page) & hw::page_read) || (intended_access(page) & hw::page_execute))
    {
        return false;
    }
    ++page_pool.backing()->counters.scanned;
    if (page.recent)
    {
        page.recent = false;
        return false;
    }
    const auto* owner = owned_frame(pages, page);
    if (!owner)
    {
        return false;
    }
    const auto frame = *owner;
    const auto pins = page_pool.pin_count(frame);
    if (!pins || pins.value() || page_pool.reference_count(frame.address) != 1 || page_pool.is_shared(frame.address))
    {
        if (pins && page.sampled_access)
        {
            static_cast<void>(restore_sample(resources, index));
        }
        return false;
    }

    if (!page.sampled_access)
    {
        const auto sample = hw::sample_reference(resources.native_space, page.virtual_address);
        const bool first = !page.aged;
        page.aged = true;
        if (sample == hw::Reference::recent || (first && sample == hw::Reference::cold))
        {
            return false;
        }
        const auto old = page;
        page.sampled_access = page.flags;
        page.flags = 0;
        if (!pages.publish_slice(resources.native_space, index, {&old, 1}, {}))
        {
            return false;
        }
        resources.mm.translations_changed();
        if (sample == hw::Reference::probe)
        {
            const auto current = page_pool.pin_count(frame);
            if (!current || current.value() || waited_page(page.virtual_address))
            {
                static_cast<void>(restore_sample(resources, index));
            }
            return false;
        }
    }

    if (!waited_page(page.virtual_address) && page_pool.isolate(frame))
    {
        if (auto id = packed_pages.put(page_pool, frame); id)
        {
            pages.set_packed(index, id.value());
            resources.mm.translations_changed();
            return true;
        }
        if (auto status = page_pool.finish_isolated(frame, false); !status)
        {
            runtime_failure = status;
            return false;
        }
    }
    // A refused restore leaves a sampled page. Its next access retries.
    static_cast<void>(restore_sample(resources, index));
    return false;
}
} // namespace

namespace
{
usize headroom()
{
    // Counting charges returns idle CPU credits to the frame allocator.
    const auto quota = page_pool.user_capacity_count() - page_pool.charged();
    const auto physical = page_pool.backing()->available();
    return physical < quota ? physical : quota;
}

bool unmet(const sched::ProcessResources& resources, uptr address)
{
    const auto& pages = resources.native_pages;
    const auto index = record_at(pages, address);
    return index < pages.size() && pages[index].virtual_address == address
           && (pages[index].packed() || pages[index].copy_on_write) && intended_access(pages[index]);
}

bool defer_shortage(sched::ProcessResources& resources, uptr address)
{
    const sched::AddressSpaceGate::Hold hold(resources.mm);
    address &= ~uptr{hw::page_size - 1};
    if (resources.mm.dead || !unmet(resources, address) || headroom())
    {
        return false;
    }
    resources.unfunded = address;
    page_pool.backing()->counters.urgent.store(true, std::memory_order_release);
    // Only CPU 0 reclaims, and it may be halted without a deadline.
    smp::return_work[0].post();
    return true;
}

struct ReclaimPass
{
    sched::ProcessId after{}, victim{};
    usize attempts{}, polls{};
    u64 submitted{}, polled{}, round{};
    bool active{}, flushed{};
};

constinit ReclaimPass reclaim_pass{};
constinit u64 scan_round{};

// Give each group a second observation before moving on to the next one.
void scan_batch(sched::ProcessResources& resources, u64 round)
{
    const usize count = resources.native_pages.size();
    if (resources.mm.dead || !resources.native_space.root || resources.age_cursor >= count)
    {
        resources.age_cursor = 0;
        resources.age_revisit = false;
        resources.age_round = round;
        return;
    }
    const usize first = resources.age_cursor;
    const usize end = count - first > 16 ? first + 16 : count;
    const usize before = headroom();
    bool revisit = false;
    for (usize i = first; i < end; ++i)
    {
        const bool packed = age_page(resources, i);
        const auto& page = resources.native_pages[i];
        revisit |= page.aged || page.sampled_access;
        if (packed && headroom() > before)
        {
            resources.age_cursor = i + 1;
            resources.age_revisit = false;
            return;
        }
    }
    if (revisit && !resources.age_revisit)
    {
        resources.age_revisit = true;
        return;
    }
    resources.age_revisit = false;
    resources.age_cursor = end == count ? 0 : end;
    if (!resources.age_cursor)
    {
        resources.age_round = round;
    }
}

// Housekeeping owns the process directory. Never nest two address-space gates.
void pick_victim(auto& scheduler, sched::ProcessId seat, auto& terminate)
{
    memory::Victim victim{};
    bool demand = false;
    for (auto& process : scheduler.processes())
    {
        if (process.created() || process.departed() || process.execution() != sched::ProcessExecution::user_process
            || scheduler.pending_exit(process.pid()))
        {
            continue;
        }
        auto& resources = process.resources();
        if (resources.vfork_memory)
        {
            continue;
        }
        if (!resources.mm.try_enter())
        {
            return;
        }
        if (resources.mm.dead || !resources.native_space.root)
        {
            resources.mm.leave();
            continue;
        }
        demand |= resources.unfunded && unmet(resources, resources.unfunded);
        const auto uid = process.credential_word(sched::ProcessControlBlock::CredentialWord::euid);
        const bool service = process.background() || is_system_uid(uid) || resources.oom.floor < 0;
        // Even an all-system session can have a live seat to protect.
        victim.consider(
            process.pid(),
            resources.native_pages.size(),
            page_pool.user_capacity_count(),
            resources.oom,
            process.pid() == seat ? 2
            : service             ? 1
                                  : 0
        );
        resources.mm.leave();
    }
    if (!demand || !victim.pid || headroom())
    {
        return;
    }
    auto* process = scheduler.find(victim.pid);
    if (!process)
    {
        return;
    }
    {
        auto& resources = process->resources();
        if (!resources.mm.try_enter())
        {
            return;
        }
        if (resources.oom.adjustment == -1000 || resources.mm.dead || resources.native_pages.size() != victim.pages
            || headroom())
        {
            resources.mm.leave();
            return;
        }
        resources.oom.killed = true;
        resources.oom.pages = victim.pages;
        resources.oom.score = victim.score;
        resources.mm.leave();
    }
    reclaim_pass.victim = victim.pid;
    ++page_pool.backing()->counters.kills;
    terminate(victim);
}

void reclaim_step(auto& scheduler, u64 now, sched::ProcessId seat, auto& terminate)
{
    auto* frames = page_pool.backing();
    if (!frames)
    {
        return;
    }
    auto& stats = frames->counters;
    auto& pass = reclaim_pass;
    const auto marks = memory::Watermarks::for_frames(frames->total_frames());
    const auto free = headroom();
    if (!marks.needed(free, pass.active))
    {
        pass = {};
        stats.urgent.store(false, std::memory_order_release);
        return;
    }
    if (!pass.active)
    {
        pass.active = true;
        pass.round = ++scan_round;
        if (frames->trim_clean(marks.high - free) && headroom() >= marks.high)
        {
            return;
        }
    }
    if (!pass.flushed)
    {
        // The storage loop owns the ticket. The VM only requests and observes.
        if (stats.dirty.load(std::memory_order_relaxed) && !pass.submitted)
        {
            stats.writeback.store(true, std::memory_order_release);
            pass.submitted = now ? now : 1;
            return;
        }
        // Turns can follow each other faster than a disk answers, so only a
        // clock that stands still is bounded by their number.
        if (pass.submitted && stats.writeback.load(std::memory_order_acquire) && now >= pass.submitted
            && now - pass.submitted < 100'000'000 && (now != pass.polled || ++pass.polls < 128))
        {
            pass.polled = now;
            return;
        }
        pass.flushed = true;
        if (frames->trim_clean(marks.high - free) && headroom() >= marks.high)
        {
            return;
        }
    }
    sched::ProcessControlBlock *next = nullptr, *first = nullptr;
    for (auto& process : scheduler.processes())
    {
        if (process.created() || process.departed() || process.execution() != sched::ProcessExecution::user_process
            || process.resources().vfork_memory || process.resources().age_round == pass.round)
        {
            continue;
        }
        if (!first || process.pid() < first->pid())
        {
            first = &process;
        }
        if (process.pid() > pass.after && (!next || process.pid() < next->pid()))
        {
            next = &process;
        }
    }
    if (!next)
    {
        next = first;
    }
    if (next)
    {
        pass.after = next->pid();
        auto& resources = next->resources();
        if (resources.mm.try_enter())
        {
            scan_batch(resources, pass.round);
            resources.mm.leave();
        }
    }
    else
    {
        pass.round = ++scan_round;
        pass.flushed = false;
        pass.submitted = pass.polls = 0;
    }
    if (headroom())
    {
        stats.urgent.store(false, std::memory_order_release);
        pass.attempts = 0;
        return;
    }
    if (!stats.urgent.load(std::memory_order_acquire))
    {
        pass.attempts = 0;
        return;
    }
    if (pass.victim)
    {
        auto* dying = scheduler.find(pass.victim);
        if (dying && !dying->departed())
        {
            return;
        }
        pass.victim = 0;
    }
    if (++pass.attempts >= 32 && !next)
    {
        pass.attempts = 0;
        stats.urgent.store(false, std::memory_order_release);
        pick_victim(scheduler, seat, terminate);
    }
}

// One small step on each pass of CPU 0. A thread waits for memory while
// `urgent` is set, so CPU 0 comes back at once instead of halting. A chosen
// victim frees its memory by itself, and its exit is no work for CPU 0.
void pressure_turn(auto& scheduler, u64 now, sched::ProcessId seat, auto terminate)
{
    reclaim_step(scheduler, now, seat, terminate);
    if (page_pool.backing() && page_pool.backing()->counters.urgent.load(std::memory_order_acquire)
        && !reclaim_pass.victim)
    {
        smp::return_work[0].post();
    }
}
} // namespace

void service_pressure(Kernel& kernel, u64 now)
{
    pressure_turn(
        kernel.scheduler(),
        now,
        display::seat().holder(),
        [&](const memory::Victim& victim)
        {
            emit_line(kernel.record_oom(victim));
            emit("\n");
            request_group_exit(kernel, victim.pid, {0, OK_SIGKILL});
        }
    );
}
