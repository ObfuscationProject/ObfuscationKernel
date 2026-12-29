// Included in descriptions.cpp inside ok::sched: the Linux desktop ABI objects
// (desktop_objects.hpp) -- epoll registrations, eventfd counters, timerfd
// timers, signalfd masks and flock locks -- as open description table state
// under ofd_table
// (docs/modules/desktop-abi.md).
namespace
{
constexpr auto desktop_wait = ThreadWaitReason::device_read;

EpollRegistration* first_registration(const EpollObject& set, const EpollCursor* cursor)
{
    auto* node = set.at(set.head);
    if (cursor && cursor->after)
    {
        // A removed slot can already belong to an append.
        auto* last = set.at(cursor->last);
        if (last && last->order == cursor->after)
        {
            node = set.at(last->next);
        }
        else
        {
            while (node && node->order <= cursor->after)
            {
                node = set.at(node->next);
            }
        }
    }
    return node;
}
} // namespace

Result<DesktopHandle> SchedulerState::create_desktop_object(DesktopKind kind, u64 initial, bool semaphore)
{
    const OfdGuard table(ofd_table_);
    return desktop_objects_.create(kind, initial, semaphore);
}

void SchedulerState::discard_desktop_object(DesktopHandle handle)
{
    if (handle.kind == DesktopKind::inotify)
    {
        fs::notify::release(handle);
        return;
    }
    const OfdGuard table(ofd_table_);
    desktop_objects_.release(handle);
}

namespace
{
constexpr u32 epoll_read = 1 | 0x40, epoll_write = 4 | 0x100;

bool counter_ready(const EventfdObject& counter, u32 events)
{
    return (counter.counter && (events & epoll_read))
           || (counter.counter < eventfd_counter_max && (events & epoll_write));
}

bool pipe_ready(const PipeReadiness& pipe, const OpenFileDescription& open, u32 events)
{
    return (open.readable && (!pipe.writers || (pipe.buffered && (events & epoll_read))))
           || (open.writable && (!pipe.readers || (pipe.available && (events & epoll_write))));
}

// A rearmed registration keeps its place in the current rotation. Only
// MOD pays to move the eligible suffix. Producers always append in O(1).
void rearm(EpollObject& object, EpollRegistration& node)
{
    EpollCursor cursor{.delivery = true};
    auto* next = object.candidate(cursor);
    if (!next)
    {
        object.queue(node);
        return;
    }
    const auto first = next->order;
    bool inserted = false;
    while (next)
    {
        auto& current = *next;
        cursor.after = current.turn;
        (current.scan ? cursor.scan : cursor.ready) = current.after;
        if (!inserted && current.order - first > node.order - first)
        {
            object.queue(node);
            inserted = true;
        }
        if (inserted)
        {
            object.unlink(current);
            object.queue(current);
        }
        next = object.candidate(cursor);
    }
    if (!inserted)
    {
        object.queue(node);
    }
}
} // namespace

void SchedulerState::EpollWakes::add(DesktopHandle handle, OwedWakeBatch& owed)
{
    const u32 bit = 1u << handle.slot;
    if (!(mask & bit))
    {
        mask |= bit;
        keys[handle.slot] = epoll_wait_key(handle);
        owed.owe(static_cast<u8>(desktop_wait), keys[handle.slot]);
    }
}

void SchedulerState::EpollWakes::send(SchedulerState& scheduler)
{
    while (mask)
    {
        const auto key = keys[lowest_bit(mask)];
        mask &= mask - 1;
        scheduler.wake_waiters(desktop_wait, key);
    }
}

// Under ofd_table. Publish interest before sampling the pipe under its lock.
void SchedulerState::watch_epoll(EpollRegistration& node, const OpenFileDescription& open, bool added)
{
    auto& object = *node.owner;
    bool ready = true;
    if (auto* counter = desktop_objects_.eventfd(open.desktop))
    {
        ready = counter_ready(*counter, node.entry.events);
    }
    else if (
        open.pipe < pipes_.size() && !open.node && !open.unix_endpoint && !open.unix_datagram
        && open.unix_write_pipe == invalid_description
    )
    {
        if (added)
        {
            auto& source = pipe_watches_[open.pipe];
            node.pipe_next = source.head;
            if (source.head)
            {
                source.head->pipe_back = &node.pipe_next;
            }
            node.pipe_back = &source.head;
            source.head = &node;
            source.interested.store(true, std::memory_order_release);
        }
        const auto state = pipe_readiness(open.pipe);
        ready = !state || pipe_ready(state.value(), open, node.entry.events);
    }
    else
    {
        node.scan = true;
    }
    if (ready && !added && !node.turn)
    {
        rearm(object, node);
    }
    else if (ready)
    {
        object.queue(node);
    }
    else
    {
        object.unlink(node);
    }
}

void SchedulerState::announce_counter(
    u16 description,
    const EventfdObject& counter,
    u32 event,
    EpollWakes& wakes,
    OwedWakeBatch& owed
)
{
    for (auto* node = descriptions_.watches(description); node; node = node->reverse)
    {
        if (node->entry.disabled)
        {
            continue;
        }
        if (!counter_ready(counter, node->entry.events))
        {
            node->owner->unlink(*node);
            continue;
        }
        // A read is an event for writers only, a write for readers only.
        if (!(node->entry.events & event))
        {
            continue;
        }
        wakes.add(open_description(node->owner->description)->desktop, owed);
        ++node->entry.edge;
        node->owner->queue(*node);
    }
}

void SchedulerState::announce_pipe(u16 pipe, bool readable)
{
    auto& source = pipe_watches_[pipe];
    if (!source.interested.load(std::memory_order_acquire))
    {
        return;
    }
    EpollWakes wakes;
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        if (!source.head)
        {
            source.interested.store(false, std::memory_order_release);
            return;
        }
        const auto state = pipe_readiness(pipe);
        for (auto* node = source.head; node; node = node->pipe_next)
        {
            const auto* open = open_description(node->entry.description);
            if (node->entry.disabled || !(readable ? open->readable : open->writable))
            {
                continue;
            }
            if (state && !pipe_ready(state.value(), *open, node->entry.events))
            {
                node->owner->unlink(*node);
                continue;
            }
            wakes.add(open_description(node->owner->description)->desktop, owed);
            ++node->entry.edge;
            node->owner->queue(*node);
        }
    }
    wakes.send(*this);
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
        auto* found = object->find(target, fd);
        if (operation == 2)
        {
            if (!found)
            {
                return Status::not_found("epoll_ctl target is not registered");
            }
            object->remove(*found);
        }
        else if (operation == 1)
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
            if (auto status = object->add(
                    pipe_pages_,
                    descriptions_.watches(target),
                    {.description = target, .fd = fd, .events = events, .data = data}
                );
                !status)
            {
                return status;
            }
            watch_epoll(*descriptions_.watches(target), *watched, true);
        }
        else if (operation == 3)
        {
            if (!found)
            {
                return Status::not_found("epoll_ctl target is not registered");
            }
            found->entry.events = events;
            found->entry.data = data;
            found->entry.disabled = false;
            found->entry.edge = 0;
            ++found->modification;
            watch_epoll(*found, *watched, false);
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

Result<usize> SchedulerState::epoll_registrations(u16 epoll, std::span<EpollEntry> output, EpollCursor* cursor)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    if (!object)
    {
        return Status::invalid_argument("epoll_wait descriptor is not an epoll instance");
    }
    usize count = 0;
    auto* node = first_registration(*object, cursor);
    while (node && count < output.size())
    {
        if (!node->entry.disabled)
        {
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

Result<usize> SchedulerState::epoll_registrations(u16 epoll, EpollSnapshot& output, EpollCursor* cursor)
{
    if (output.owner_ || shutdown_admission_closed_)
    {
        return Status::busy("epoll snapshot unavailable");
    }
    const OfdGuard table(ofd_table_);
    auto* open = open_description(epoll);
    auto* object = open && open->references ? desktop_objects_.epoll(open->desktop) : nullptr;
    const bool delivery = cursor && (cursor->delivery || cursor->scan_only);
    if (delivery && cursor->generation && (!object || object->generation != cursor->generation))
    {
        // A nested instance closed. Never follow its description into a new set.
        cursor->more = false;
        return usize{0};
    }
    if (!object)
    {
        return Status::invalid_argument("epoll_wait descriptor is not an epoll instance");
    }
    output.owner_ = this;
    output.revision_ = object->snapshot();
    if (delivery)
    {
        cursor->generation = object->generation;
        auto* node = object->candidate(*cursor);
        while (node && output.count_ < output.tickets_.size())
        {
            output.tickets_[output.count_] = {
                node->order,
                node->modification,
                node->index,
                node->scan,
                static_cast<u8>(open->desktop.slot),
                object->generation
            };
            output.entries_[output.count_++] = node->entry;
            // Save the turn and both successors before close or DEL can free this page.
            cursor->after = node->turn;
            (node->scan ? cursor->scan : cursor->ready) = node->after;
            node = object->candidate(*cursor);
        }
        cursor->more = node != nullptr;
        return output.count_;
    }
    const auto limit = cursor ? usize{8} : object->count;
    if (!output.entries_.ensure(pipe_pages_, limit))
    {
        return Status::no_memory("epoll snapshot storage exhausted");
    }
    if (open->references == ~usize{0})
    {
        return Status::overflow("epoll reference limit exceeded");
    }
    output.epoll_ = epoll;
    ++open->references;
    auto* node = first_registration(*object, cursor);
    while (node && output.count_ < limit)
    {
        const auto& entry = node->entry;
        if (cursor)
        {
            cursor->last = node->index;
            cursor->after = node->order;
        }
        node = object->at(node->next);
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
    if (cursor)
    {
        cursor->more = node != nullptr;
    }
    return output.count_;
}

namespace
{
const EpollRegistration* current_watch(const DesktopObjects& objects, EpollTicket ticket)
{
    auto* set = const_cast<DesktopObjects&>(objects).epoll({DesktopKind::epoll, ticket.instance, ticket.generation});
    return set ? set->current(ticket) : nullptr;
}
} // namespace

bool SchedulerState::epoll_current(EpollTicket ticket) const
{
    const OfdGuard table(ofd_table_);
    return current_watch(desktop_objects_, ticket);
}

std::optional<PollSource> SchedulerState::poll_source(u16 id, EpollTicket ticket) const
{
    const OfdGuard table(ofd_table_);
    if (ticket.generation)
    {
        const auto* watch = current_watch(desktop_objects_, ticket);
        if (!watch || watch->entry.description != id)
        {
            return {};
        }
    }
    const auto* open = open_description(id);
    if (!open || !open->references || open->reservation)
    {
        return {};
    }
    return PollSource{
        .desktop = open->desktop,
        .module_file = open->module_file,
        .pty_endpoint = open->pty_endpoint,
        .native_tcp_handle = open->native_tcp_handle,
        .native_udp_handle = open->native_udp_handle,
        .native_shared_file = open->native_shared_file,
        .display = open->node ? open->node->display_node() : fs::DisplayNode{},
        .fifo_peer_generation = open->fifo_peer_generation,
        .flags = open->flags,
        .pid_target = open->pid_target,
        .process_job = open->process_job,
        .pipe = open->pipe,
        .unix_write_pipe = open->unix_write_pipe,
        .child_events = open->child_events,
        .readable = open->readable,
        .writable = open->writable,
        .input_console = open->input_console,
        .console = open->console,
        .node = open->node != nullptr,
        .unix_endpoint = static_cast<bool>(open->unix_endpoint)
    };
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
    if (auto* found = object->find(target, fd))
    {
        if (oneshot || edge)
        {
            // Other parked owners must see a consumed edge or one-shot. It
            // is no edge of this instance for the sets that watch it.
            ++object->retired;
            if (oneshot)
            {
                found->entry.disabled = true;
            }
            if (oneshot || !found->scan)
            {
                object->unlink(*found);
            }
            if (edge && found->scan)
            {
                found->entry.edge = epoll_edge_valid | stamp;
            }
        }
    }
}

// Only the kernel-lock owner delivers. Announcements can cross user copy.
void SchedulerState::epoll_finish(u16 epoll, EpollTicket ticket, u64 sampled, bool reported, bool partial, u64 stamp)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    auto* object = open ? desktop_objects_.epoll(open->desktop) : nullptr;
    auto* node = object ? object->current(ticket) : nullptr;
    if (!node)
    {
        return;
    }
    auto& entry = node->entry;
    if (!reported)
    {
        if (!node->scan && entry.edge == sampled)
        {
            object->unlink(*node);
        }
        return;
    }
    const bool edge = (entry.events & 0x80000000u) && (!node->scan || !(stamp & epoll_edge_valid));
    entry.disabled = entry.events & 0x40000000u;
    if (edge || entry.disabled || partial)
    {
        ++object->retired;
    }
    if (!node->turn)
    {
        return;
    }
    object->unlink(*node);
    if (node->scan && edge)
    {
        entry.edge = epoll_edge_valid | stamp;
    }
    // A newer edge is still owed even if the old one was delivered.
    if (!edge || node->scan || entry.edge != sampled)
    {
        object->queue(*node);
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

void SchedulerState::timerfd_clock_changed()
{
    for (usize i = 0; i < max_timerfd_objects; ++i)
    {
        DesktopHandle handle;
        {
            const OfdGuard table(ofd_table_);
            handle = desktop_objects_.wall_timer(i);
        }
        if (handle)
        {
            wake_waiters(desktop_wait, timerfd_wait_key(handle));
        }
    }
}

Result<SchedulerState::TimerSetting> SchedulerState::timerfd_settime(
    u16 description,
    TimerfdTime sample,
    u64 next,
    u64 interval,
    bool realtime
)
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
        desktop_objects_.expire(description, *timer, timer->now(sample));
        previous = {timer->next ? timer->next - timer->now(sample) : 0, timer->interval};
        owed.owe(static_cast<u8>(desktop_wait), key);
        // Linux timerfd_setup: a new setting drops unread expirations.
        timer->expirations = 0;
        timer->realtime = realtime && next;
        timer->next = next;
        timer->interval = next ? interval : 0;
        desktop_objects_.expire(description, *timer, timer->now(sample));
    }
    wake_waiters(desktop_wait, key);
    return previous;
}

Result<SchedulerState::TimerSetting> SchedulerState::timerfd_gettime(u16 description, TimerfdTime sample)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    desktop_objects_.expire(description, *timer, timer->now(sample));
    return TimerSetting{timer->next ? timer->next - timer->now(sample) : 0, timer->interval};
}

Result<u64> SchedulerState::timerfd_read(
    u16 description,
    TimerfdTime sample,
    bool park,
    u64& wake_at,
    WaitTicket& ticket
)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references ? desktop_objects_.timerfd(open->desktop) : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    desktop_objects_.expire(description, *timer, timer->now(sample));
    wake_at = timer->deadline(sample);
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

Result<SchedulerState::TimerfdReadiness> SchedulerState::timerfd_readiness(
    u16 description,
    TimerfdTime sample,
    DesktopHandle expected
)
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(description);
    auto* timer = open && open->references && (!expected || open->desktop == expected)
                      ? desktop_objects_.timerfd(open->desktop)
                      : nullptr;
    if (!timer)
    {
        return Status::bad_descriptor("descriptor is not a timerfd");
    }
    desktop_objects_.expire(description, *timer, timer->now(sample));
    return TimerfdReadiness{timer->expirations != 0, timer->deadline(sample), timer->total};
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
    EpollWakes wakes;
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
        announce_counter(description, *counter, epoll_write, wakes, owed);
    }
    wakes.send(*this);
    wake_waiters(desktop_wait, key);
    return value;
}

Status SchedulerState::eventfd_write(u16 description, u64 value, bool park)
{
    if (value == ~u64{0})
    {
        return Status::invalid_argument("eventfd cannot add 2^64-1");
    }
    EpollWakes wakes;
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
        announce_counter(description, *counter, epoll_read, wakes, owed);
    }
    wakes.send(*this);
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
