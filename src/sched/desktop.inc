// Included in descriptions.cpp inside ok::sched: the Linux desktop ABI objects
// (desktop_objects.hpp) -- epoll registrations, eventfd counters, timerfd
// timers, signalfd masks and flock locks -- as open description table state
// under ofd_table
// (docs/modules/desktop-abi.md).
namespace
{
constexpr auto desktop_wait = ThreadWaitReason::device_read;
} // namespace

Result<DesktopHandle> SchedulerState::create_desktop_object(DesktopKind kind, u64 initial, bool semaphore)
{
    const OfdGuard table(ofd_table_);
    return desktop_objects_.create(kind, initial, semaphore);
}

void SchedulerState::discard_desktop_object(DesktopHandle handle)
{
    const OfdGuard table(ofd_table_);
    desktop_objects_.release(handle);
}

Status SchedulerState::epoll_control(u16 epoll, u32 operation, u16 target, i32 fd, u32 events, u64 data)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return Status::invalid_argument("epoll_ctl descriptor is not an epoll instance");
    }
    const auto* watched = open_description(target);
    if (!watched || !watched->references)
    {
        return Status::bad_descriptor("epoll_ctl target is not open");
    }
    auto* found = object->find(target, fd);
    if (operation == 2)
    {
        if (!found)
        {
            return Status::not_found("epoll_ctl target is not registered");
        }
        object->remove(*found);
        return {};
    }
    if (operation == 1)
    {
        if (found)
        {
            return Status::already_exists("epoll_ctl target is already registered");
        }
        if (object->count == max_epoll_entries)
        {
            return Status::no_space("epoll instance registration table is full");
        }
        object->description = epoll;
        if (watched->desktop.kind == DesktopKind::epoll)
        {
            const auto below = epoll_chain(target, false, epoll);
            if (below > max_epoll_nesting || epoll_chain(epoll, true, target) + 1 + below > max_epoll_nesting)
            {
                return Status{StatusCode::too_many_symlinks, "epoll_ctl would close a loop or nest too deep"};
            }
        }
        return object->add(pipe_pages_, descriptions_.watches(target), {target, fd, events, data});
    }
    if (operation == 3)
    {
        if (!found)
        {
            return Status::not_found("epoll_ctl target is not registered");
        }
        found->entry.events = events;
        found->entry.data = data;
        found->entry.disabled = false;
        found->entry.edge_valid = false; // Linux re-checks and reports a ready target.
        return {};
    }
    return Status::invalid_argument("unknown epoll_ctl operation");
}

Result<usize>
SchedulerState::epoll_registrations(u16 epoll, std::span<EpollEntry> output, EpollCursor* cursor, bool hold)
{
    if (hold && shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return Status::invalid_argument("epoll_wait descriptor is not an epoll instance");
    }
    usize count = 0;
    auto* node = object->at(object->head);
    if (cursor && cursor->after)
    {
        // A removed slot can already belong to an append.
        auto* last = object->at(cursor->last);
        if (last && last->order == cursor->after)
        {
            node = object->at(last->next);
        }
        else
        {
            while (node && node->order <= cursor->after)
            {
                node = object->at(node->next);
            }
        }
    }
    while (node && count < output.size())
    {
        if (!node->entry.disabled)
        {
            if (hold)
            {
                // A registered target has a reference: its last release
                // takes it out of every set under this lock.
                ++open_description(node->entry.description)->references;
            }
            output[count++] = node->entry;
        }
        if (cursor)
        {
            cursor->last = node->index;
            cursor->after = node->order;
        }
        node = object->at(node->next);
    }
    if (cursor)
    {
        cursor->more = node != nullptr;
    }
    return count;
}

Result<bool> EpollWalk::next()
{
    release();
    if (!cursor_.more)
    {
        return false;
    }
    auto listed = owner_.epoll_registrations(epoll_, entries_, &cursor_, true);
    if (!listed)
    {
        return listed.status();
    }
    count_ = listed.value();
    return count_ != 0;
}

void EpollWalk::release()
{
    while (count_)
    {
        const auto id = entries_[--count_].description;
        if (auto status = owner_.release_description(id); !status)
        {
            owner_.record_resource_failure(status, -1, id, 0, false);
        }
    }
}

void SchedulerState::epoll_reported_entry(u16 epoll, u16 target, i32 fd, bool oneshot, bool edge, u32 stamp)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return;
    }
    if (auto* found = object->find(target, fd))
    {
        if (oneshot)
        {
            found->entry.disabled = true;
        }
        if (edge)
        {
            found->entry.edge_valid = true;
            found->entry.edge_stamp = stamp;
        }
    }
}

// Under ofd_table: the length of the longest chain of epoll instances from
// `from`, up through the instances that watch it or down through those it
// watches; past the nesting limit once the chain meets `stop` (Linux
// ep_loop_check). It goes level by level and takes an instance once a level,
// however many registrations lead to it.
usize SchedulerState::epoll_chain(u16 from, bool up, u16 stop)
{
    struct Level
    {
        std::array<u16, max_epoll_objects> instances{};
        usize count{};

        void add(u16 id)
        {
            for (usize i = 0; i < count; ++i)
            {
                if (instances[i] == id)
                {
                    return;
                }
            }
            instances[count++] = id;
        }
    };

    Level level{};
    level.add(from);
    for (usize depth = 0; depth <= max_epoll_nesting; ++depth)
    {
        Level next{};
        for (usize i = 0; i < level.count; ++i)
        {
            const auto id = level.instances[i];
            if (id == stop)
            {
                return max_epoll_nesting + 1;
            }
            if (up)
            {
                for (const auto* found = descriptions_.watches(id); found; found = found->reverse)
                {
                    next.add(found->owner->description);
                }
                continue;
            }
            const auto* object = desktop_objects_.epoll(open_description(id)->desktop);
            for (const auto* found = object->at(object->head); found; found = object->at(found->next))
            {
                if (open_description(found->entry.description)->desktop.kind == DesktopKind::epoll)
                {
                    next.add(found->entry.description);
                }
            }
        }
        if (!next.count)
        {
            return depth;
        }
        level = next;
    }
    return max_epoll_nesting + 1;
}

Result<SchedulerState::TimerSetting> SchedulerState::timerfd_settime(u16 description, u64 now, u64 next, u64 interval)
{
    OwedWakeBatch owed{owed_wakes_};
    u64 key{};
    TimerSetting previous{};
    {
        const OfdGuard table(ofd_table_);
        const auto* open = open_description(description);
        auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
        if (!timer)
        {
            return Status::bad_descriptor("descriptor is not a timerfd");
        }
        key = timerfd_wait_key(open->desktop);
        timer->expire(now);
        previous = {timer->next ? timer->next - now : 0, timer->interval};
        owed.owe(static_cast<u8>(desktop_wait), key);
        // Linux timerfd_setup: a new setting drops unread expirations.
        timer->expirations = 0;
        timer->next = next;
        timer->interval = next ? interval : 0;
        timer->expire(now);
    }
    wake_waiters(desktop_wait, key);
    return previous;
}

Result<SchedulerState::TimerSetting> SchedulerState::timerfd_gettime(u16 description, u64 now)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    timer->expire(now);
    return TimerSetting{timer->next ? timer->next - now : 0, timer->interval};
}

Result<u64> SchedulerState::timerfd_read(u16 description, u64 now, bool park, u64& wake_at, WaitTicket& ticket)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    timer->expire(now);
    wake_at = timer->next;
    if (!timer->expirations)
    {
        if (park)
        {
            auto registered = register_current_wait(desktop_wait, timerfd_wait_key(open->desktop));
            if (!registered)
            {
                return registered.status();
            }
            ticket = registered.value();
        }
        return Status::would_block("timerfd has not expired");
    }
    const u64 count = timer->expirations;
    timer->expirations = 0;
    return count;
}

Result<SchedulerState::TimerfdReadiness> SchedulerState::timerfd_readiness(u16 description, u64 now)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    timer->expire(now);
    return TimerfdReadiness{timer->expirations != 0, timer->next, timer->total};
}

Status SchedulerState::signalfd_set_mask(u16 description, SignalMask mask)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* signals = open && open->references ? desktop_objects_.signalfd(open->desktop) : nullptr;
    if (!signals)
    {
        return Status::invalid_argument("descriptor is not a signalfd");
    }
    signals->mask = mask;
    return {};
}

Result<SignalMask> SchedulerState::signalfd_mask(u16 description) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* signals =
        open && open->references ? const_cast<DesktopObjects&>(desktop_objects_).signalfd(open->desktop) : nullptr;
    if (!signals)
    {
        return Status::invalid_argument("descriptor is not a signalfd");
    }
    return signals->mask;
}

Result<u64> SchedulerState::eventfd_read(u16 description, bool park)
{
    OwedWakeBatch owed{owed_wakes_};
    u64 key{}, value{};
    {
        const OfdGuard table(ofd_table_);
        const auto* open = open_description(description);
        auto* counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
        if (!counter)
        {
            return Status::bad_descriptor("descriptor is not an eventfd");
        }
        key = eventfd_wait_key(open->desktop);
        if (!counter->counter)
        {
            if (park)
            {
                if (auto ticket = register_current_wait(desktop_wait, key); !ticket)
                {
                    return ticket.status();
                }
            }
            return Status::would_block("eventfd counter is zero");
        }
        value = counter->semaphore ? 1 : counter->counter;
        owed.owe(static_cast<u8>(desktop_wait), key);
        counter->counter -= value;
    }
    wake_waiters(desktop_wait, key);
    return value;
}

Status SchedulerState::eventfd_write(u16 description, u64 value, bool park)
{
    if (value == ~u64{0})
    {
        return Status::invalid_argument("eventfd cannot add 2^64-1");
    }
    OwedWakeBatch owed{owed_wakes_};
    u64 key{};
    {
        const OfdGuard table(ofd_table_);
        const auto* open = open_description(description);
        auto* counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
        if (!counter)
        {
            return Status::bad_descriptor("descriptor is not an eventfd");
        }
        key = eventfd_wait_key(open->desktop);
        if (value > eventfd_counter_max - counter->counter)
        {
            if (park)
            {
                if (auto ticket = register_current_wait(desktop_wait, key); !ticket)
                {
                    return ticket.status();
                }
            }
            return Status::would_block("eventfd counter would overflow");
        }
        if (!value)
        {
            return {};
        }
        owed.owe(static_cast<u8>(desktop_wait), key);
        counter->counter += value;
    }
    wake_waiters(desktop_wait, key);
    return {};
}

Result<SchedulerState::EventfdReadiness> SchedulerState::eventfd_readiness(u16 description) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    const auto* counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
    if (!counter)
    {
        return Status::bad_descriptor("descriptor is not an eventfd");
    }
    return EventfdReadiness{counter->counter != 0, counter->counter < eventfd_counter_max};
}

Status SchedulerState::flock(u64 key, u16 owner, u32 operation, bool park)
{
    OwedWakeBatch owed{owed_wakes_};
    bool released = false;
    Status status{};
    {
        const OfdGuard table(ofd_table_);
        const auto* open = open_description(owner);
        if (!open || !open->references)
        {
            return Status::bad_descriptor("flock descriptor is not open");
        }
        // Owed before any change a waiter could observe (spec 4.10).
        owed.owe(static_cast<u8>(desktop_wait), flock_wait_key(key));
        u32 uid{};
        const auto capacity = claimable(max_flock_entries, system_flock_entries, &uid);
        status = desktop_objects_.flock(key, owner, operation, released, capacity, uid);
        if (status.code() == StatusCode::would_block && park)
        {
            if (auto ticket = register_current_wait(desktop_wait, flock_wait_key(key)); !ticket)
            {
                status = ticket.status();
            }
        }
    }
    if (released)
    {
        wake_waiters(desktop_wait, flock_wait_key(key));
    }
    return status;
}

i32 SchedulerState::desktop_timer_clock(u16 description) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    const auto* timer =
        open && open->references ? const_cast<DesktopObjects&>(desktop_objects_).timerfd(open->desktop) : nullptr;
    return timer ? timer->clock : -1;
}

usize SchedulerState::desktop_live_objects() const
{
    const OfdGuard table(ofd_table_);
    return desktop_objects_.live_objects();
}

usize SchedulerState::flock_count() const
{
    const OfdGuard table(ofd_table_);
    return desktop_objects_.flock_count();
}
