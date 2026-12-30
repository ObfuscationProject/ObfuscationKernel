// Included in descriptions.cpp inside ok::sched. Queue edges own canonical OFDs.
UnixReceive::UnixReceive(
    SchedulerState& owner,
    ProcessResources& resources,
    u16 description,
    u16 pipe,
    u64 revision,
    u64 token,
    bool peek,
    bool close_on_exec
)
    : owner_(&owner)
    , resources_(&resources)
    , description_(description)
    , pipe_(pipe)
    , revision_(revision)
    , token_(token)
    , peek_(peek)
    , close_on_exec_(close_on_exec)
{
}

UnixReceive::UnixReceive(UnixReceive&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , resources_(std::exchange(other.resources_, nullptr))
    , description_(other.description_)
    , pipe_(other.pipe_)
    , record_(other.record_)
    , revision_(other.revision_)
    , token_(other.token_)
    , bytes_(other.bytes_)
    , held_count_(other.held_count_)
    , message_size_(other.message_size_)
    , sender_(other.sender_)
    , peek_(other.peek_)
    , close_on_exec_(other.close_on_exec_)
    , truncated_(other.truncated_)
    , credentials_(other.credentials_)
    , held_(other.held_)
    , fds_(other.fds_)
{
    other.held_count_ = 0;
}

UnixReceive::~UnixReceive()
{
    cancel();
}

Result<usize> UnixReceive::commit()
{
    return owner_ ? owner_->commit_unix_receive(*this)
                  : Result<usize>{Status::bad_descriptor("UNIX receive has already completed")};
}

void UnixReceive::cancel()
{
    if (owner_)
    {
        owner_->cancel_unix_receive(*this);
    }
}

bool SchedulerState::canonical_unix_description(u16 id) const
{
    const auto* open = open_description(id);
    if (open && open->unix_datagram)
    {
        return open->references && unix_endpoint(id) && open->pipe < pipes_.size() && pipes_[open->pipe].datagram;
    }
    return open && open->references && open->readable && open->writable && open->pipe < pipes_.size()
           && open->unix_write_pipe < pipes_.size() && open->pipe != open->unix_write_pipe && pipes_[open->pipe].used
           && pipes_[open->unix_write_pipe].used && !open->node && !open->native_udp_handle && !open->native_tcp_handle
           && !open->native_shared_file && !open->pty_endpoint && !open->console && !open->input_console
           && (!open->unix_endpoint || (unix_endpoint(id) && unix_endpoint(id)->state == UnixEndpointState::connected));
}

// The caller holds the pipe lock.
usize SchedulerState::unix_read_count(u16 pipe, usize requested, u16& record) const
{
    record = invalid_description;
    const auto& buffer = pipes_[pipe];
    if (buffer.datagram)
    {
        if (!buffer.rights_count)
        {
            return 0;
        }
        record = static_cast<u16>(buffer.packet_head);
        const auto length = buffer.rights[record].end;
        return length < requested ? length : requested;
    }
    usize count = requested < buffer.size ? requested : buffer.size;
    if (!buffer.rights_count)
    {
        return count;
    }
#ifdef OK_NET_POINT
    OK_NET_POINT(rights_scans, 1);
#endif
    usize first = pipe_capacity;
    for (usize index = 0; index < buffer.rights.size(); ++index)
    {
        const auto& candidate = buffer.rights[index];
        if (candidate.used && candidate.start < count && candidate.start < first)
        {
            record = static_cast<u16>(index);
            first = candidate.start;
        }
    }
    if (record != invalid_description && buffer.rights[record].end < count)
    {
        count = buffer.rights[record].end;
    }
    return count;
}

Status SchedulerState::release_unix_record(UnixRightsRecord record)
{
    Status result{};
    // Remove every queue classification before invoking any provider callback.
    // The retained references themselves remain temporary external roots.
    {
        const OfdGuard table(ofd_table_);
        for (usize index = 0; index < record.count; ++index)
        {
            auto* open = open_description(record.descriptions[index]);
            if (!open || !open->unix_queue_references)
            {
                if (result)
                {
                    result = Status::bad_descriptor("UNIX queue edge lost its owner");
                }
                continue;
            }
            --open->unix_queue_references;
        }
    }
    for (usize index = 0; index < record.count; ++index)
    {
        const auto released = release_description(record.descriptions[index]);
        if (result && !released)
        {
            result = released;
        }
    }
    return result;
}

// The final close to finish its wakes owns retirement. No old waker can
// still name the buffer when a callback reuses it.
Status SchedulerState::finish_pipe_close(u16 pipe)
{
    std::array<UnixRightsRecord, max_unix_records> records{};
    {
        const OfdGuard table(ofd_table_);
        const PipeGuard guard(pipe_locks_[pipe]);
        if (--pipes_[pipe].closing || pipe_has_endpoint(pipe, false) || pipe_has_endpoint(pipe, true))
        {
            return {};
        }
        records = pipes_[pipe].rights;
        rights_in_flight_.fetch_sub(pipes_[pipe].rights_count, std::memory_order_acq_rel);
        pipes_[pipe].size = 0;
        trim_pipe_pages(pipes_[pipe]);
        pipes_[pipe] = {}; // A callback may immediately reuse this slot.
    }
    Status result{};
    for (const auto& record : records)
    {
        if (record.used)
        {
            const auto released = release_unix_record(record);
            if (result && !released)
            {
                result = released;
            }
        }
    }
    return result;
}

UnixRightsRecord SchedulerState::consume_unix_bytes_locked(u16 pipe, usize count, u16 record)
{
    smp::check_held(pipe_locks_[pipe], "SchedulerState::consume_unix_bytes_locked");
    UnixRightsRecord detached{};
    auto& buffer = pipes_[pipe];
    if (buffer.datagram && record < buffer.rights.size())
    {
        // A short receive discards the tail, including on a zero-byte read.
        count = buffer.rights[record].end;
        buffer.packet_head = (buffer.packet_head + 1) % max_unix_records;
    }
    else if (!count)
    {
        return detached;
    }
    if (record < buffer.rights.size() && buffer.rights[record].used)
    {
        detached = buffer.rights[record];
        buffer.rights[record] = {};
        --buffer.rights_count;
        rights_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    }
    buffer.head = buffer.position(count);
    buffer.consume_writers(count);
    buffer.size -= count;
    trim_pipe_pages(buffer);
    // A preview pins the stream and depends only on its prefix.
    ++buffer.revision;
    if (!buffer.rights_count)
    {
        return detached;
    }
#ifdef OK_NET_POINT
    OK_NET_POINT(rights_scans, 1);
#endif
    for (auto& remaining : buffer.rights)
    {
        if (remaining.used)
        {
            remaining.start -= count;
            remaining.end -= count;
        }
    }
    return detached;
}

void SchedulerState::consume_unix_bytes(u16 pipe, usize count, u16 record)
{
    if (!count || pipe >= pipes_.size())
    {
        return;
    }
    UnixRightsRecord detached{};
    OwedWakeBatch owed{owed_wakes_};
    {
        const PipeGuard guard(pipe_locks_[pipe]);
        detached = consume_unix_bytes_locked(pipe, count, record);
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
    }
    wake_waiters(ThreadWaitReason::pipe_write, pipe);
    if (detached.used)
    {
        const auto released = release_unix_record(detached);
        record_resource_failure(released, -1, invalid_description, 0, false);
    }
    // No buffer or description pointer is used after provider callbacks.
}

// Rights move under ofd_table, then the stream's pipe lock (spec 4.13).
Result<usize> SchedulerState::send_unix_rights(
    ProcessResources& resources,
    i32 fd,
    std::span<const std::byte> payload,
    std::span<const i32> descriptors,
    bool nonblocking,
    UnixPeerCredentials sender,
    const fs::SocketPathReference* target,
    std::string_view abstract,
    u64* wait_key,
    const OpenFileDescription* expected
)
{
    static_cast<void>(nonblocking); // This immediate slice never arms an unresumable wait.
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (descriptors.size() > max_unix_rights)
    {
        return Status::message_size("UNIX rights bound exceeded");
    }
    u16 description = invalid_description;
    std::array<u16, max_unix_rights> ids{};
    u16 pipe = invalid_description;
    usize count{};
    OwedWakeBatch owed{owed_wakes_};
    {
        const FilesGuard files(resources.files_lock.lock());
        const auto* slot = resources.files.entry(fd);
        if (!slot || !slot->used || (expected && slot->open != expected))
        {
            return Status::bad_descriptor("UNIX send needs an open descriptor");
        }
        description = slot->description;
        for (usize index = 0; index < descriptors.size(); ++index)
        {
            const auto* passed = resources.files.entry(descriptors[index]);
            ids[index] = passed && passed->used ? passed->description : invalid_description;
        }
        const OfdGuard table(ofd_table_);
        if (!canonical_unix_description(description))
        {
            return Status::unsupported("rights transfer needs a canonical UNIX stream");
        }
        for (usize index = 0; index < descriptors.size(); ++index)
        {
            const auto* open = open_description(ids[index]);
            if (!open || !open->references)
            {
                return Status::bad_descriptor("UNIX right has no live description");
            }
            if (open->process_local())
            {
                return Status::invalid_argument("process-local descriptors cannot be transferred");
            }
            // A description passed n times takes n references in this hold.
            usize taken{};
            for (usize other = 0; other < descriptors.size(); ++other)
            {
                taken += ids[other] == ids[index];
            }
            if (open->references > ~usize{0} - taken)
            {
                return Status::overflow("open description reference limit exceeded");
            }
        }
        const auto* source = open_description(description);
        UnixEndpoint* receiver{};
        if (source->unix_datagram)
        {
            auto& local = *unix_endpoint(description);
            if (payload.size() > pipe_capacity)
            {
                return Status::message_size("UNIX datagram exceeds ring");
            }
            if (source->shutdown_mask & 2)
            {
                return Status::broken_pipe("UNIX sender shut down");
            }
            if (source->unix_options.pass_credentials && local.state == UnixEndpointState::unbound)
            {
                if (auto status = autobind_locked(local); !status)
                {
                    return status;
                }
            }
            auto handle = local.destination;
            if (target || !abstract.empty())
            {
                auto lookup = datagram_target(target, abstract);
                if (!lookup)
                {
                    return lookup.status();
                }
                handle = lookup.value();
            }
            if (!handle)
            {
                return Status::not_initialized("UNIX datagram needs a destination");
            }
            const auto* peer = datagram_peer(handle);
            if (!peer)
            {
                if (handle == local.destination)
                {
                    local.destination = {};
                }
                return Status::connection_refused("UNIX datagram receiver closed");
            }
            receiver = &unix_endpoints_[handle.slot];
            if (receiver->destination && receiver->destination != source->unix_endpoint)
            {
                return Status::permission("UNIX receiver has another peer");
            }
            pipe = peer->pipe;
            if (wait_key)
            {
                *wait_key = u64{pipe} + 1;
            }
        }
        else
        {
            if (target || !abstract.empty())
            {
                return Status::busy("stream is connected");
            }
            if (payload.empty())
            {
                return usize{0};
            }
            pipe = source->unix_write_pipe;
        }
        const PipeGuard guard(pipe_locks_[pipe]);
        if (pipes_[pipe].shut || !pipe_has_endpoint(pipe, false))
        {
            return Status::broken_pipe("UNIX peer has closed");
        }
        auto& buffer = pipes_[pipe];
        if (buffer.revision == ~u64{0})
        {
            return Status::overflow("stream revision cannot wrap");
        }
        const auto available = buffer.available();
        if (receiver ? payload.size() > available || buffer.rights_count == max_unix_records : !available)
        {
            return Status::would_block("UNIX stream is full");
        }
        u16 record = invalid_description;
        if (receiver)
        {
            record = static_cast<u16>((buffer.packet_head + buffer.rights_count) % max_unix_records);
            receiver->senders[record] = unix_endpoint(description)->local_name;
            receiver->identities[record] = sender;
        }
        else if (!descriptors.empty())
        {
            for (usize index = 0; index < buffer.rights.size(); ++index)
            {
                if (!buffer.rights[index].used)
                {
                    record = static_cast<u16>(index);
                    break;
                }
            }
            if (record == invalid_description)
            {
                return Status::would_block("UNIX rights records are full");
            }
        }
        count = payload.size() < available ? payload.size() : available;
        if (!receiver && !buffer.mark_writer(sender, count))
        {
            return Status::would_block("UNIX sender table full");
        }
        // Each right holds one reference of a live description (no first
        // retain, so no provider call) and one queue edge.
        for (usize index = 0; index < descriptors.size(); ++index)
        {
            auto* open = open_description(ids[index]);
            ++open->references;
            ++open->unix_queue_references;
        }
        buffer.transfer(buffer.size, payload.first(count));
        if (record != invalid_description)
        {
            buffer.rights[record] = UnixRightsRecord{
                .used = true,
                .start = buffer.size,
                .end = buffer.size + count,
                .count = descriptors.size(),
                .descriptions = ids
            };
            ++buffer.rights_count;
            rights_in_flight_.fetch_add(1, std::memory_order_acq_rel);
        }
        buffer.size += count;
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), pipe);
    }
    wake_waiters(ThreadWaitReason::pipe_read, pipe);
    return count;
}

// The slot reservations under files, then ofd_table and the stream's pipe
// lock for the preview and the references (files -> ofd_table -> pipe).
Result<UnixReceive> SchedulerState::prepare_unix_receive(
    ProcessResources& resources,
    i32 fd,
    std::span<std::byte> preview,
    usize descriptor_capacity,
    bool peek,
    bool close_on_exec,
    bool nonblocking,
    usize credential_capacity,
    const OpenFileDescription* expected
)
{
    const auto capacity = descriptor_capacity;
    const auto destination = preview;
    i32 missing = -1;
    for (;;)
    {
        if (missing >= 0)
        {
            if (auto status = resources.files.ensure(missing, pipe_pages_, &resources.files_lock); !status)
            {
                return status;
            }
            missing = -1;
        }
        descriptor_capacity = capacity;
        preview = destination;
        const FilesGuard files(resources.files_lock.lock());
        const auto* slot = resources.files.entry(fd);
        if (!slot || !slot->used || (expected && slot->open != expected))
        {
            return Status::bad_descriptor("UNIX receive needs an open descriptor");
        }
        const auto description = slot->description;
        const OfdGuard table(ofd_table_);
        if (!canonical_unix_description(description))
        {
            return Status::unsupported("rights receive needs a canonical UNIX stream");
        }
        auto* open = open_description(description);
        const auto pipe = open->pipe;
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        if (!buffer.shut
            && (buffer.datagram ? !buffer.rights_count
                                : !preview.empty() && !buffer.size && pipe_has_endpoint(pipe, true)))
        {
            return Status::would_block("UNIX stream has no buffered data");
        }
        // On Linux only a receive that may wait learns that a datagram socket
        // was shut for reading; the others keep finding it empty.
        if (buffer.datagram && !buffer.rights_count && resources.personality == UserPersonality::linux
            && (nonblocking || (open->flags & 0x0800u)))
        {
            return Status::would_block("UNIX datagram socket is empty");
        }
        if (buffer.revision == ~u64{0} || next_unix_receive_token_ == ~u64{0} || active_unix_receives_ == ~usize{0}
            || resources.unix_receive_operations == ~usize{0} || open->references == ~usize{0})
        {
            return Status::overflow("UNIX prepared operation limit exceeded");
        }
        if (shutdown_admission_closed_)
        {
            return Status::denied("scheduler shutdown admission is closed");
        }
        const bool pass = open->unix_options.pass_credentials;
        if (pass && credential_capacity < descriptor_capacity)
        {
            descriptor_capacity = credential_capacity;
        }
        if (pass && buffer.ranges && buffer.writers_by_range[0].end < preview.size())
        {
            preview = preview.first(buffer.writers_by_range[0].end);
        }
        // A right the receive would hold whose description cannot take another
        // reference fails the receive before anything changes.
        u16 pending = invalid_description;
        // Linux stream MSG_PEEK can return the next queued rights even when
        // the data buffer only covers the preceding ordinary bytes. Never
        // look past a credential boundary or consume the record on a peek.
        auto extent = preview.size();
        if (peek && extent && !buffer.datagram && resources.personality == UserPersonality::linux)
        {
            extent = pass && buffer.ranges ? buffer.writers_by_range[0].end : buffer.size;
        }
        const auto bytes = unix_read_count(pipe, extent, pending);
        if (pending != invalid_description)
        {
            const auto& record = buffer.rights[pending];
            const auto limit = descriptor_capacity < max_unix_rights ? descriptor_capacity : max_unix_rights;
            const auto held = record.count < limit ? record.count : limit;
            for (usize index = 0; index < held; ++index)
            {
                const auto* right = open_description(record.descriptions[index]);
                usize taken{};
                for (usize other = 0; other < held; ++other)
                {
                    taken += record.descriptions[other] == record.descriptions[index];
                }
                if (right && right->references > ~usize{0} - taken)
                {
                    return Status::overflow("open description reference limit exceeded");
                }
            }
            // Grow outside all three locks, then revalidate the stream and rights.
            i32 start = 0;
            for (usize i = 0; i < held; ++i)
            {
                const auto number = resources.files.lowest_free(start, resources.limits.descriptors());
                if (number < 0)
                {
                    break;
                }
                if (!resources.files.entry(number))
                {
                    missing = number;
                    break;
                }
                start = number + 1;
            }
            if (missing >= 0)
            {
                continue;
            }
        }
        ++open->references; // The operation's hold of the stream.
        const auto token = next_unix_receive_token_++;
        std::optional<UnixReceive> prepared;
        prepared.emplace(UnixReceive{*this, resources, description, pipe, buffer.revision, token, peek, close_on_exec});
        auto& operation = *prepared;
        ++active_unix_receives_;
        ++resources.unix_receive_operations;
        if (!buffer.datagram && pass)
        {
            // As on Linux, the end of the stream carries credentials too, those of nobody.
            operation.credentials_ =
                buffer.ranges ? buffer.writers_by_range[0].identity : UnixPeerCredentials{0, 65534, 65534};
        }
        operation.record_ = pending;
        operation.bytes_ = bytes < preview.size() ? bytes : preview.size();
        operation.message_size_ = operation.bytes_;
        if (buffer.datagram && operation.record_ != invalid_description)
        {
            const auto& endpoint = *unix_endpoint(description);
            operation.sender_ = endpoint.senders[operation.record_];
            operation.message_size_ = buffer.rights[operation.record_].end;
            if (pass)
            {
                operation.credentials_ = endpoint.identities[operation.record_];
            }
        }
        buffer.transfer(0, preview.first(operation.bytes_));
        if (operation.record_ != invalid_description)
        {
            const auto& record = buffer.rights[operation.record_];
            const auto limit = descriptor_capacity < max_unix_rights ? descriptor_capacity : max_unix_rights;
            i32 start = 0;
            while (operation.held_count_ < record.count && operation.held_count_ < limit)
            {
                const auto number = resources.files.lowest_free(start, resources.limits.descriptors());
                if (number < 0)
                {
                    break;
                }
                start = number + 1;
                const auto id = record.descriptions[operation.held_count_];
                auto* held = open_description(id);
                // A right's description is live (its queue edge holds it).
                if (!held || !held->references || held->references == ~usize{0})
                {
                    break;
                }
                ++held->references;
                resources.files.assign(number, {.reservation = operation.token_});
                operation.fds_[operation.held_count_] = number;
                operation.held_[operation.held_count_++] = id;
            }
            operation.truncated_ = operation.held_count_ != record.count;
        }
        return std::move(operation);
    }
}

void SchedulerState::cancel_unix_receive(UnixReceive& operation)
{
    const auto description = operation.description_;
    const auto held = operation.held_;
    const auto count = operation.held_count_;
    auto& resources = *operation.resources_;
    {
        const FilesGuard files(resources.files_lock.lock());
        for (usize index = 0; index < count; ++index)
        {
            auto* slot = resources.files.entry(operation.fds_[index]);
            if (slot && slot->reservation == operation.token_)
            {
                resources.files.assign(operation.fds_[index], {});
            }
        }
        --resources.unix_receive_operations;
        const OfdGuard table(ofd_table_);
        --active_unix_receives_;
    }
    operation.owner_ = nullptr;
    operation.resources_ = nullptr;
    operation.held_count_ = 0;
    for (usize index = 0; index < count; ++index)
    {
        record_resource_failure(release_description(held[index]), -1, held[index], 0, false);
    }
    record_resource_failure(release_description(description), -1, description, 0, false);
}

Result<usize> SchedulerState::commit_unix_receive(UnixReceive& operation)
{
    auto& resources = *operation.resources_;
    const auto description = operation.description_;
    const auto pipe = operation.pipe_;
    const auto record = operation.record_;
    const auto count = operation.bytes_;
    const auto peek = operation.peek_;
    UnixRightsRecord detached{};
    bool stale{};
    const char* why{};
    OwedWakeBatch owed{owed_wakes_};
    {
        const FilesGuard files(resources.files_lock.lock());
        const OfdGuard table(ofd_table_);
        if (!canonical_unix_description(description) || pipe >= pipes_.size())
        {
            stale = true;
            why = "UNIX receive preview became stale";
        }
        else
        {
            const PipeGuard guard(pipe_locks_[pipe]);
            if (!pipes_[pipe].used || pipes_[pipe].revision != operation.revision_)
            {
                stale = true;
                why = "UNIX receive preview became stale";
            }
            for (usize index = 0; !stale && index < operation.held_count_; ++index)
            {
                const auto* slot = resources.files.entry(operation.fds_[index]);
                if (!slot || slot->used || slot->reservation != operation.token_)
                {
                    stale = true;
                    why = "UNIX receive descriptor reservation became stale";
                }
            }
            if (!stale)
            {
                for (usize index = 0; index < operation.held_count_; ++index)
                {
                    resources.files.assign(
                        operation.fds_[index],
                        FileDescriptor{
                            .used = true,
                            .close_on_exec = operation.close_on_exec_,
                            .description = operation.held_[index],
                            .open = open_description(operation.held_[index]),
                            .installation = operation.token_
                        }
                    );
                }
                --resources.unix_receive_operations;
                --active_unix_receives_;
                // Held references become descriptor ownership without another fallible retain.
                if (!peek)
                {
                    detached = consume_unix_bytes_locked(pipe, count, record);
                }
                if (!peek && (count || record != invalid_description))
                {
                    owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
                }
            }
        }
    }
    if (stale)
    {
        cancel_unix_receive(operation);
        return Status::busy(why);
    }
    operation.owner_ = nullptr;
    operation.resources_ = nullptr;
    if (!peek && (count || record != invalid_description))
    {
        wake_waiters(ThreadWaitReason::pipe_write, pipe);
    }
    if (detached.used)
    {
        record_resource_failure(release_unix_record(detached), -1, invalid_description, 0, false);
    }
    record_resource_failure(release_description(description), -1, description, 0, false);
    return count;
}

// Runs only while rights are in flight. The graph is built and one queue
// edge is detached under ofd_table, reading each pipe under its own lock;
// the detached references are released after the lock is dropped.
Status SchedulerState::collect_unix_rights()
{
    {
        // One collection at a time; the flag is claimed under ofd_table.
        const OfdGuard table(ofd_table_);
        if (collecting_unix_rights_)
        {
            return {};
        }
        collecting_unix_rights_ = true;
    }
    Status result{};
    for (;;)
    {
        u16 pending_child = invalid_description;
        UnixRightsRecord detached{};
        {
            const OfdGuard table(ofd_table_);
            std::array<bool, max_process_pipes> reachable{};
            descriptions_.trace(
                [&](u16 id, auto mark)
                {
                    if (const auto* endpoint = unix_endpoint(id);
                        endpoint && endpoint->state == UnixEndpointState::listening)
                    {
                        for (usize i = 0; i < endpoint->pending_count; ++i)
                        {
                            mark(endpoint->pending[i]);
                        }
                    }
                    if (!canonical_unix_description(id))
                    {
                        return;
                    }
                    const auto pipe = open_description(id)->pipe;
                    if (reachable[pipe])
                    {
                        return;
                    }
                    reachable[pipe] = true;
                    const PipeGuard guard(pipe_locks_[pipe]);
                    for (const auto& record : pipes_[pipe].rights)
                    {
                        if (record.used)
                        {
                            for (usize i = 0; i < record.count; ++i)
                            {
                                mark(record.descriptions[i]);
                            }
                        }
                    }
                },
                [&](u16 id)
                {
                    if (pending_child != invalid_description)
                    {
                        return;
                    }
                    if (auto* endpoint = unix_endpoint(id);
                        endpoint && endpoint->state == UnixEndpointState::listening && endpoint->pending_count)
                    {
                        pending_child = endpoint->pending[--endpoint->pending_count];
                        endpoint->pending[endpoint->pending_count] = invalid_description;
                    }
                }
            );
            for (usize pipe = 0; pending_child == invalid_description && pipe < pipes_.size() && !detached.used; ++pipe)
            {
                if (reachable[pipe])
                {
                    continue;
                }
                const PipeGuard guard(pipe_locks_[pipe]);
                if (!pipes_[pipe].used)
                {
                    continue;
                }
                for (usize record = 0; record < pipes_[pipe].rights.size(); ++record)
                {
                    if (pipes_[pipe].rights[record].used)
                    {
                        detached = pipes_[pipe].rights[record];
                        pipes_[pipe].rights[record] = {};
                        --pipes_[pipe].rights_count;
                        rights_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                        if (pipes_[pipe].revision != ~u64{0})
                        {
                            ++pipes_[pipe].revision;
                        }
                        break;
                    }
                }
            }
            // A later release must see an idle collector or be in this scan.
            if (pending_child == invalid_description && !detached.used)
            {
                collecting_unix_rights_ = false;
                return result;
            }
        }
        if (pending_child != invalid_description)
        {
            const auto released = release_unix_pending(pending_child);
            if (result && !released)
            {
                result = released;
            }
            continue;
        }
        const auto released = release_unix_record(detached);
        if (result && !released)
        {
            result = released;
        }
        // Callback-driven reuse requires a fresh graph, never a borrowed pointer.
    }
}
