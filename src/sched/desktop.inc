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
    OwedWakeBatch owed{owed_wakes_};
    u64 key{};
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
        usize index = 0;
        while (index < object->count
               && !(object->entries[index].description == target && object->entries[index].fd == fd))
        {
            ++index;
        }
        const bool found = index < object->count;
        if (operation == 2)
        {
            if (!found)
            {
                return Status::not_found("epoll_ctl target is not registered");
            }
            DesktopObjects::remove_entry(*object, index);
        }
        else if (operation == 1)
        {
            if (found)
            {
                return Status::already_exists("epoll_ctl target is already registered");
            }
            if (object->count == object->entries.size())
            {
                return Status::no_space("epoll instance registration table is full");
            }
            if (watched->desktop.kind == DesktopKind::epoll && epoll_reaches_locked(target, epoll, 0))
            {
                return Status{StatusCode::too_many_symlinks, "epoll_ctl would close a loop or nest too deep"};
            }
            object->description = epoll;
            object->entries[object->count++] = {.description = target, .fd = fd, .events = events, .data = data};
        }
        else if (operation == 3)
        {
            if (!found)
            {
                return Status::not_found("epoll_ctl target is not registered");
            }
            object->entries[index].events = events;
            object->entries[index].data = data;
            object->entries[index].disabled = false;
            object->entries[index].edge = 0;
        }
        else
        {
            return Status::invalid_argument("unknown epoll_ctl operation");
        }
        key = epoll_wait_key(open->desktop);
        owed.owe(static_cast<u8>(desktop_wait), key);
        desktop_objects_.changed(*object);
    }
    wake_waiters(desktop_wait, key);
    return {};
}

EpollSnapshot::~EpollSnapshot()
{
    if (epoll_ == invalid_description)
    {
        return;
    }
    const auto drop = [&](u16 id)
    {
        if (auto status = owner_->release_description(id); !status)
        {
            owner_->record_resource_failure(status, -1, id, 0, false);
        }
    };
    for (usize i = 0; i < count_; ++i)
    {
        drop(entries_[i].description);
    }
    drop(epoll_);
}

Result<usize> SchedulerState::epoll_registrations(u16 epoll, EpollSnapshot& output)
{
    if (output.owner_ || shutdown_admission_closed_)
    {
        return Status::busy("epoll snapshot unavailable");
    }
    const OfdGuard table(ofd_table_);
    auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return Status::invalid_argument("epoll_wait descriptor is not an epoll instance");
    }
    if (open->references == ~usize{0})
    {
        return Status::overflow("epoll reference limit exceeded");
    }
    output.owner_ = this;
    output.epoll_ = epoll;
    output.revision_ = object->snapshot();
    ++open->references;
    for (usize index = 0; index < object->count; ++index)
    {
        const auto& entry = object->entries[index];
        if (entry.disabled)
        {
            continue;
        }
        auto* target = open_description(entry.description);
        if (!target || !target->references || target->reservation)
        {
            return Status::bad_descriptor("epoll target retired");
        }
        if (target->references == ~usize{0})
        {
            return Status::overflow("epoll target reference limit exceeded");
        }
        ++target->references;
        output.entries_[output.count_++] = entry;
    }
    return output.count_;
}

u32 SchedulerState::epoll_revision(u16 epoll) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    const auto* object =
        open && open->references ? const_cast<DesktopObjects&>(desktop_objects_).epoll(open->desktop) : nullptr;
    return object ? object->snapshot() : 0;
}

u32 SchedulerState::epoll_edges(u16 epoll) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    const auto* object =
        open && open->references ? const_cast<DesktopObjects&>(desktop_objects_).epoll(open->desktop) : nullptr;
    return object ? object->revision : 0;
}

void SchedulerState::epoll_reported_entry(u16 epoll, u16 target, i32 fd, bool oneshot, bool edge, u64 stamp)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return;
    }
    for (usize index = 0; index < object->count; ++index)
    {
        if (object->entries[index].description == target && object->entries[index].fd == fd)
        {
            // Other parked owners must see a consumed edge or one-shot. It
            // is no edge of this instance for the sets that watch it.
            ++object->retired;
            if (oneshot)
            {
                object->entries[index].disabled = true;
            }
            if (edge)
            {
                object->entries[index].edge = epoll_edge_valid | stamp;
            }
        }
    }
}

// Under ofd_table: whether `from` is the epoll description `epoll` or one of
// the instances it watches, transitively, reaches it; past the nesting limit
// counts as reaching (Linux ep_loop_check and EP_MAX_NESTS).
bool SchedulerState::epoll_reaches_locked(u16 from, u16 epoll, usize depth) const
{
    if (from == epoll)
    {
        return true;
    }
    if (depth >= max_epoll_nesting)
    {
        return true;
    }
    const auto* open = open_description(from);
    auto* object =
        open && open->references ? const_cast<DesktopObjects&>(desktop_objects_).epoll(open->desktop) : nullptr;
    if (!object)
    {
        return false;
    }
    for (usize index = 0; index < object->count; ++index)
    {
        const auto* watched = open_description(object->entries[index].description);
        if (watched && watched->references && watched->desktop.kind == DesktopKind::epoll
            && epoll_reaches_locked(object->entries[index].description, epoll, depth + 1))
        {
            return true;
        }
    }
    return false;
}

bool SchedulerState::epoll_reaches(u16 target, u16 epoll) const
{
    const OfdGuard table(ofd_table_);
    return epoll_reaches_locked(target, epoll, 0);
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
        desktop_objects_.expire(description, *timer, now);
        previous = {timer->next ? timer->next - now : 0, timer->interval};
        owed.owe(static_cast<u8>(desktop_wait), key);
        // Linux timerfd_setup: a new setting drops unread expirations.
        timer->expirations = 0;
        timer->next = next;
        timer->interval = next ? interval : 0;
        desktop_objects_.expire(description, *timer, now);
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
    desktop_objects_.expire(description, *timer, now);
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
    desktop_objects_.expire(description, *timer, now);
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
    desktop_objects_.expire(description, *timer, now);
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
