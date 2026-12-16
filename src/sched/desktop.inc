// Included in descriptions.cpp inside ok::sched: the Linux desktop ABI objects
// (desktop_objects.hpp) -- epoll registrations, eventfd counters and flock
// locks -- as open description table state under ofd_table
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
    const auto *open = open_description(epoll);
    auto *object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object) return Status::invalid_argument("epoll_ctl descriptor is not an epoll instance");
    const auto *watched = open_description(target);
    if (!watched || !watched->references) return Status::bad_descriptor("epoll_ctl target is not open");
    usize index = 0;
    while (index < object->count && !(object->entries[index].description == target && object->entries[index].fd == fd))
        ++index;
    const bool found = index < object->count;
    if (operation == 2)
    {
        if (!found) return Status::not_found("epoll_ctl target is not registered");
        DesktopObjects::remove_entry(*object, index);
        return {};
    }
    if (operation == 1)
    {
        if (found) return Status::already_exists("epoll_ctl target is already registered");
        if (object->count == object->entries.size()) return Status::no_space("epoll instance registration table is full");
        object->entries[object->count++] = {target, fd, events, data, false};
        return {};
    }
    if (operation == 3)
    {
        if (!found) return Status::not_found("epoll_ctl target is not registered");
        object->entries[index].events = events;
        object->entries[index].data = data;
        object->entries[index].disabled = false;
        return {};
    }
    return Status::invalid_argument("unknown epoll_ctl operation");
}

Result<usize> SchedulerState::epoll_registrations(u16 epoll, std::span<EpollEntry> output) const
{
    const OfdGuard table(ofd_table_);
    const auto *open = open_description(epoll);
    auto *object = open && open->references
        ? const_cast<DesktopObjects &>(desktop_objects_).epoll(open->desktop) : nullptr;
    if (!object) return Status::invalid_argument("epoll_wait descriptor is not an epoll instance");
    usize count = 0;
    for (usize index = 0; index < object->count && count < output.size(); ++index)
        if (!object->entries[index].disabled) output[count++] = object->entries[index];
    return count;
}

void SchedulerState::epoll_disable(u16 epoll, u16 target, i32 fd)
{
    const OfdGuard table(ofd_table_);
    const auto *open = open_description(epoll);
    auto *object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object) return;
    for (usize index = 0; index < object->count; ++index)
        if (object->entries[index].description == target && object->entries[index].fd == fd)
            object->entries[index].disabled = true;
}

Result<u64> SchedulerState::eventfd_read(u16 description, bool park)
{
    OwedWakeBatch owed{owed_wakes_};
    u64 key{}, value{};
    {
        const OfdGuard table(ofd_table_);
        const auto *open = open_description(description);
        auto *counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
        if (!counter) return Status::bad_descriptor("descriptor is not an eventfd");
        key = eventfd_wait_key(open->desktop);
        if (!counter->counter)
        {
            if (park)
                if (auto ticket = register_current_wait(desktop_wait, key); !ticket) return ticket.status();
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
    if (value == ~u64{0}) return Status::invalid_argument("eventfd cannot add 2^64-1");
    OwedWakeBatch owed{owed_wakes_};
    u64 key{};
    {
        const OfdGuard table(ofd_table_);
        const auto *open = open_description(description);
        auto *counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
        if (!counter) return Status::bad_descriptor("descriptor is not an eventfd");
        key = eventfd_wait_key(open->desktop);
        if (value > eventfd_counter_max - counter->counter)
        {
            if (park)
                if (auto ticket = register_current_wait(desktop_wait, key); !ticket) return ticket.status();
            return Status::would_block("eventfd counter would overflow");
        }
        if (!value) return {};
        owed.owe(static_cast<u8>(desktop_wait), key);
        counter->counter += value;
    }
    wake_waiters(desktop_wait, key);
    return {};
}

Result<SchedulerState::EventfdReadiness> SchedulerState::eventfd_readiness(u16 description) const
{
    const OfdGuard table(ofd_table_);
    const auto *open = open_description(description);
    const auto *counter = open && open->references ? desktop_objects_.eventfd(open->desktop) : nullptr;
    if (!counter) return Status::bad_descriptor("descriptor is not an eventfd");
    return EventfdReadiness{counter->counter != 0, counter->counter < eventfd_counter_max};
}

Status SchedulerState::flock(u64 key, u16 owner, u32 operation, bool park)
{
    OwedWakeBatch owed{owed_wakes_};
    bool released = false;
    {
        const OfdGuard table(ofd_table_);
        const auto *open = open_description(owner);
        if (!open || !open->references) return Status::bad_descriptor("flock descriptor is not open");
        // Owed before any change a waiter could observe (spec 4.10).
        if (operation == 8 || operation == 1) owed.owe(static_cast<u8>(desktop_wait), flock_wait_key(key));
        auto status = desktop_objects_.flock(key, owner, operation, released);
        if (status.code() == StatusCode::would_block && park)
            if (auto ticket = register_current_wait(desktop_wait, flock_wait_key(key)); !ticket) return ticket.status();
        if (!status) return status;
    }
    if (released) wake_waiters(desktop_wait, flock_wait_key(key));
    return {};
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
