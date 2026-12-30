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
           || (open.writable && (!pipe.readers || (pipe.available >= pipe_capacity && (events & epoll_write))));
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

void SchedulerState::EpollWakes::send(SchedulerState& scheduler, WakeSource source)
{
    while (mask)
    {
        const auto key = keys[lowest_bit(mask)];
        mask &= mask - 1;
        scheduler.wake_waiters(desktop_wait, key, source);
    }
}

void SchedulerState::link_epoll_channel(u16 id, usize side, ThreadWaitReason reason, u64 key)
{
    auto& link = descriptions_.source(id).channels[side];
    link.detach();
    auto& bucket = channel_watches_[wake_sequence_bucket(reason, key)];
    link = {bucket.head, &bucket.head, key, id, static_cast<u8>(reason)};
    if (link.next)
    {
        link.next->back = &link.next;
    }
    bucket.head = &link;
    bucket.interested.store(true, std::memory_order_release);
}

void SchedulerState::link_unix_channels(u16 id, const OpenFileDescription& open)
{
    if (!descriptions_.watches(id))
    {
        return;
    }
    if (open.pipe == invalid_description)
    {
        link_epoll_channel(id, 0, ThreadWaitReason::pipe_read, unix_listener_wait_key(id));
        return;
    }
    auto outgoing = open.unix_write_pipe;
    if (open.unix_endpoint && open.unix_datagram)
    {
        const auto* peer = datagram_peer(unix_endpoint(id)->destination);
        outgoing = peer ? peer->pipe : open.pipe;
    }
    link_epoll_channel(id, 0, ThreadWaitReason::pipe_read, open.pipe);
    link_epoll_channel(id, 1, ThreadWaitReason::pipe_write, outgoing);
}

// Install links before sampling. A provider outside ofd_table gets an initial probe.
void SchedulerState::watch_epoll(EpollRegistration& node, const OpenFileDescription& open, bool added, u64 tcp_channel)
{
    using R = ThreadWaitReason;
    const auto id = node.entry.description;
    auto& object = *node.owner;
    if (added)
    {
        node.source = &descriptions_.source(id);
        ++node.source->registrations;
    }
    bool ready = true;
    if (auto* counter = desktop_objects_.eventfd(open.desktop))
    {
        ready = counter_ready(*counter, node.entry.events);
    }
    else if (auto* timer = desktop_objects_.timerfd(open.desktop))
    {
        if (node.timer == 0xff)
        {
            node.timer = open.desktop.slot;
            auto& group = object.timers[node.timer];
            if (!group.enabled++)
            {
                group.description = id;
                object.schedule(node.timer, timer->next, timer->realtime);
            }
        }
        ready = timer->expirations && (node.entry.events & epoll_read);
    }
    else if (open.desktop.kind == DesktopKind::mqueue)
    {
        link_epoll_channel(id, 0, desktop_wait, mqueue_wait_key(open.desktop, false));
        link_epoll_channel(id, 1, desktop_wait, mqueue_wait_key(open.desktop, true));
        const auto events = mqueue::readiness(open.desktop);
        ready =
            ((events & 1) && (node.entry.events & epoll_read)) || ((events & 4) && (node.entry.events & epoll_write));
    }
    else if (open.desktop.kind == DesktopKind::inotify)
    {
        link_epoll_channel(id, 0, desktop_wait, inotify_wait_key(open.desktop));
        ready = (node.entry.events & epoll_read) && fs::notify::available(open.desktop);
    }
    else if (open.module_file)
    {
        // Other modules may share readiness across separate opens.
        if (added)
        {
            const auto device = open.node ? open.node->module_device() : fs::ModuleDevice{};
            node.scan = device.major != fs::window_major || device.minor != fs::window_minor;
            if (!node.scan)
            {
                link_epoll_channel(id, 0, desktop_wait, fs::module_file_wait_key(open.module_file));
            }
        }
    }
    else if (open.pty_endpoint)
    {
        link_epoll_channel(id, 0, R::pty_read, pty_wait_key(open.pty_endpoint));
        link_epoll_channel(id, 1, R::pty_write, pty_wait_key(open.pty_endpoint));
    }
    else if (open.route.socket)
    {
        link_epoll_channel(id, 0, R::device_read, route_wait_key(id));
    }
    else if (open.native_udp_handle)
    {
        link_epoll_channel(id, 0, R::udp_receive, open.native_udp_handle & 0xffu);
        link_epoll_channel(id, 1, R::udp_receive, ~u64{0});
    }
    else if (open.native_tcp_handle && tcp_channel)
    {
        if (node.scan)
        {
            object.unlink(node);
            node.scan = false;
        }
        link_epoll_channel(id, 0, R::tcp_stream, tcp_channel);
    }
    else if (open.unix_endpoint || open.unix_write_pipe != invalid_description)
    {
        link_unix_channels(id, open);
    }
    else if (open.pipe < pipes_.size())
    {
        if (open.readable)
        {
            link_epoll_channel(id, 0, R::pipe_read, open.pipe);
        }
        if (open.writable)
        {
            link_epoll_channel(id, 1, R::pipe_write, open.pipe);
        }
        const auto state = pipe_readiness(open.pipe);
        ready = !state || pipe_ready(state.value(), open, node.entry.events);
    }
    else
    {
        // Console membership and seat leases belong to the caller.
        node.scan = true;
        if (open.desktop.kind == DesktopKind::epoll && node.child == 0xff)
        {
            node.child = open.desktop.slot;
            ++object.children[node.child];
        }
    }
    if (ready && !added && !node.turn && !node.waiting)
    {
        rearm(object, node);
    }
    else if (ready && !node.waiting)
    {
        object.queue(node);
    }
    else if (!ready)
    {
        object.unlink(node);
        object.rest(node);
    }
}

// A stream may acquire or drop its endpoint after ADD. The service gate
// orders the change with both registration and endpoint notifications.
void SchedulerState::tcp_poll_channel_changed(net::TcpStreamHandle stream, u64 channel)
{
    EpollWakes wakes;
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        const auto id = descriptions_.stream_description(stream);
        if (id == invalid_description || !descriptions_.watches(id))
        {
            return;
        }
        if (channel)
        {
            link_epoll_channel(id, 0, ThreadWaitReason::tcp_stream, channel);
        }
        else
        {
            descriptions_.source(id).detach();
        }
        for (auto* node = descriptions_.watches(id); node; node = node->reverse)
        {
            node->owner->unlink(*node);
            ++node->modification;
            node->scan = !channel;
            node->entry.edge = 0;
            if (!node->entry.disabled)
            {
                node->owner->queue(*node);
                wakes.add(open_description(node->owner->description)->desktop, owed);
            }
        }
    }
    wakes.send(*this);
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

void SchedulerState::wake_window_file(ModuleFileHandle file)
{
    const auto key = fs::module_file_wait_key(file);
    announce_channel(desktop_wait, key, WakeSource::thread);
    wake_waiters(desktop_wait, key);
}

void SchedulerState::announce_channel(ThreadWaitReason reason, u64 key, WakeSource source)
{
    if (reason == desktop_wait && (key >> 56) == (timerfd_wait_key({}) >> 56))
    {
        EpollWakes wakes;
        OwedWakeBatch owed{owed_wakes_};
        {
            const OfdGuard table(ofd_table_);
            const DesktopHandle timer{DesktopKind::timerfd, static_cast<u16>(key), static_cast<u32>(key >> 16)};
            if (desktop_objects_.timerfd(timer))
            {
                desktop_objects_.timer_sets(
                    timer.slot,
                    [&](EpollObject& set, u8 slot) { wakes.add({DesktopKind::epoll, slot, set.generation}, owed); }
                );
            }
        }
        wakes.send(*this, source);
        return;
    }
    auto& bucket = channel_watches_[wake_sequence_bucket(reason, key)];
    if (!bucket.interested.load(std::memory_order_acquire))
    {
        return;
    }
    EpollWakes wakes;
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        if (!bucket.head)
        {
            bucket.interested.store(false, std::memory_order_release);
            return;
        }
        for (auto* link = bucket.head; link; link = link->next)
        {
            if (link->key != key || link->reason != static_cast<u8>(reason))
            {
                continue;
            }
            const auto id = link->description;
            const auto* open = open_description(id);
            const bool pipe =
                open->pipe < pipes_.size() && !open->unix_endpoint && open->unix_write_pipe == invalid_description;
            const bool output =
                reason == ThreadWaitReason::pty_write || (reason == ThreadWaitReason::udp_receive && key == ~u64{0});
            for (auto* node = descriptions_.watches(id); node; node = node->reverse)
            {
                if (node->entry.disabled || node->scan || (output && !(node->entry.events & epoll_write)))
                {
                    continue;
                }
                if (open->desktop.kind == DesktopKind::mqueue
                    && !(node->entry.events & ((key & 0x8000) ? epoll_write : epoll_read)))
                {
                    continue;
                }
                if (pipe)
                {
                    const auto state = pipe_readiness(open->pipe);
                    if (state && !pipe_ready(state.value(), *open, node->entry.events))
                    {
                        node->owner->unlink(*node);
                        continue;
                    }
                }
                wakes.add(open_description(node->owner->description)->desktop, owed);
                ++node->entry.edge;
                node->owner->queue(*node);
            }
        }
    }
    wakes.send(*this, source);
}

Status SchedulerState::epoll_control(
    u16 epoll,
    u32 operation,
    u16 target,
    i32 fd,
    u32 events,
    u64 data,
    u64 tcp_channel
)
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
            watch_epoll(*descriptions_.watches(target), *watched, true, tcp_channel);
        }
        else if (operation == 3)
        {
            if (!found)
            {
                return Status::not_found("epoll_ctl target is not registered");
            }
            if (object->quiet(*found))
            {
                object->unlink(*found);
            }
            found->entry.events = events;
            found->entry.data = data;
            found->entry.disabled = false;
            if (!found->waiting)
            {
                found->entry.edge = 0;
            }
            ++found->modification;
            watch_epoll(*found, *watched, false, tcp_channel);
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

Result<usize> SchedulerState::epoll_registrations(
    u16 epoll,
    EpollSnapshot& output,
    EpollCursor* cursor,
    ImmediateEpoll* immediate
)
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
    // Without another reference no other caller can deliver from this set.
    if (immediate)
    {
        if (!delivery || open->references != 1 || object->scan_list.first != EpollObject::none)
        {
            return Status::busy("epoll needs the full provider pass");
        }
        if (!immediate->timers
            && (object->earliest(false) != EpollObject::none || object->earliest(true) != EpollObject::none))
        {
            return Status::would_block("epoll timer sample needed");
        }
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
            if (immediate)
            {
                // The counter and ticket share this lock. Admit the sample together.
                const auto* target = open_description(node->entry.description);
                if (const auto* counter = desktop_objects_.eventfd(target->desktop))
                {
                    const auto bits = (counter->counter ? epoll_read : 0)
                                      | (counter->counter < eventfd_counter_max ? epoll_write : 0);
                    immediate->counters[output.count_] = node->entry.events & bits;
                }
            }
            auto& sampled = output.entries_[output.count_++];
            sampled = node->entry;
            sampled.edge = object->edge(*node);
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
        .unix_endpoint = static_cast<bool>(open->unix_endpoint),
        .route_socket = open->route.socket,
        .route_ready = open->route.ready()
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
            if (oneshot || !found->scan)
            {
                object->unlink(*found);
                if (oneshot)
                {
                    found->entry.disabled = true;
                    object->disable(*found);
                }
                else
                {
                    object->rest(*found);
                }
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
        if (!node->scan && object->edge(*node) == sampled)
        {
            object->unlink(*node);
            object->rest(*node);
        }
        return;
    }
    const bool edge = (entry.events & 0x80000000u) && (!node->scan || !(stamp & epoll_edge_valid));
    entry.disabled = entry.events & 0x40000000u;
    if (edge || entry.disabled || partial)
    {
        ++object->retired;
    }
    if (entry.disabled)
    {
        object->unlink(*node);
        object->disable(*node);
        return;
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
    if (!edge || node->scan || object->edge(*node) != sampled)
    {
        object->queue(*node);
    }
    else
    {
        object->rest(*node);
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

SchedulerState::EpollTimer SchedulerState::epoll_timer(u16 epoll, u32 generation, bool wall) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(epoll);
    const auto* set = open ? const_cast<DesktopObjects&>(desktop_objects_).epoll(open->desktop) : nullptr;
    if (set && (!generation || generation == set->generation))
    {
        if (const auto id = set->earliest(wall); id != EpollObject::none)
        {
            return {open_description(id)->desktop, id};
        }
    }
    return {};
}

void SchedulerState::expire_timer(u16 id, TimerfdObject& timer, u64 now, bool setting)
{
    const bool expired = timer.expire(now);
    if (!expired && !setting)
    {
        return;
    }
    const auto slot = open_description(id)->desktop.slot;
    u32 parents{};
    desktop_objects_.timer_sets(
        slot,
        [&](EpollObject& set, u8 instance)
        {
            set.schedule(slot, timer.next, timer.realtime);
            if (expired)
            {
                parents |= 1u << instance;
                set.expire(slot);
            }
        }
    );
    if (parents)
    {
        desktop_objects_.expired(parents);
    }
}

void SchedulerState::timerfd_clock_changed()
{
    wake_waiters(desktop_wait, mqueue_timed_key);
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
        expire_timer(description, *timer, timer->now(sample));
        previous = {timer->next ? timer->next - timer->now(sample) : 0, timer->interval};
        owed.owe(static_cast<u8>(desktop_wait), key);
        // Linux timerfd_setup: a new setting drops unread expirations.
        timer->expirations = 0;
        timer->realtime = realtime && next;
        timer->next = next;
        timer->interval = next ? interval : 0;
        expire_timer(description, *timer, timer->now(sample), true);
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
    expire_timer(description, *timer, timer->now(sample));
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
    expire_timer(description, *timer, timer->now(sample));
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
    expire_timer(description, *timer, timer->now(sample));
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
        counter->publish();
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
        // A successful write of zero also notifies edge-triggered readers.
        owed.owe(static_cast<u8>(desktop_wait), key);
        counter->counter += value;
        counter->publish();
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
