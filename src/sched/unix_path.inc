// Included in descriptions.cpp inside ok::sched. Endpoint ownership is under ofd_table.
UnixAccept::UnixAccept(UnixAccept&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
    , resources_(std::exchange(other.resources_, nullptr))
    , listener_(other.listener_)
    , child_(other.child_)
    , endpoint_(other.endpoint_)
    , token_(other.token_)
    , fd_(other.fd_)
    , close_on_exec_(other.close_on_exec_)
    , status_flags_(other.status_flags_)
    , peer_(other.peer_)
{
}

UnixAccept::~UnixAccept()
{
    cancel();
}

Result<i32> UnixAccept::commit()
{
    return owner_ ? owner_->commit_unix_accept(*this)
                  : Result<i32>{Status::bad_descriptor("UNIX accept has already retired")};
}

void UnixAccept::cancel()
{
    if (owner_)
    {
        owner_->cancel_unix_accept(*this);
    }
}

const SchedulerState::UnixEndpoint* SchedulerState::unix_endpoint(u16 description) const
{
    const auto* open = open_description(description);
    if (!open || !open->unix_endpoint)
    {
        return nullptr;
    }
    const auto handle = open->unix_endpoint;
    const auto& endpoint = unix_endpoints_[handle.slot];
    return endpoint.used && endpoint.generation == handle.generation && endpoint.description == description ? &endpoint
                                                                                                            : nullptr;
}

SchedulerState::UnixEndpoint* SchedulerState::unix_endpoint(u16 description)
{
    return const_cast<UnixEndpoint*>(static_cast<const SchedulerState*>(this)->unix_endpoint(description));
}

bool SchedulerState::is_unix_socket(u16 description) const
{
    const OfdGuard table(ofd_table_);
    return unix_socket_locked(description);
}

bool SchedulerState::unix_socket_locked(u16 description) const
{
    const auto* open = open_description(description);
    if (!open || !open->references || !open->readable || !open->writable || open->node || open->native_udp_handle
        || open->native_tcp_handle || open->native_shared_file || open->desktop || open->console || open->input_console)
    {
        return false;
    }
    const auto* endpoint = unix_endpoint(description);
    if (!endpoint)
    {
        return !open->unix_endpoint && canonical_unix_description(description);
    }
    return open->unix_datagram || endpoint->state == UnixEndpointState::connected
               ? canonical_unix_description(description)
               : open->pipe == invalid_description && open->unix_write_pipe == invalid_description;
}

Result<UnixEndpointHandle> SchedulerState::reserve_unix_endpoint()
{
    const OfdGuard table(ofd_table_);
    if (next_unix_endpoint_generation_ == ~u64{0})
    {
        return Status::overflow("UNIX endpoint generation cannot wrap");
    }
    const auto limit = claimable(unix_endpoints_.size(), system_unix_endpoints);
    for (usize index = 0; index < limit; ++index)
    {
        if (!unix_endpoints_[index].used)
        {
            endpoint_use_.claimed(index);
            auto& endpoint = unix_endpoints_[index];
            endpoint.used = true;
            endpoint.local_name.clear();
            endpoint.peer_name.clear();
            endpoint.owns_abstract = false;
            endpoint.destination = {};
            endpoint.generation = next_unix_endpoint_generation_++;
            endpoint.description = invalid_description;
            endpoint.state = UnixEndpointState::unbound;
            endpoint.listen_credentials = {};
            endpoint.peer_credentials = {};
            endpoint.backlog = 0;
            endpoint.pending_count = 0;
            endpoint.accept_token = 0;
            endpoint.pending.fill(invalid_description);
            return UnixEndpointHandle{static_cast<u16>(index), endpoint.generation};
        }
    }
    ++endpoint_use_.refused;
    return Status::system_file_limit("pathname UNIX endpoint table is full");
}

usize SchedulerState::unix_endpoint_count() const
{
    const OfdGuard table(ofd_table_);
    usize count{};
    for (const auto& endpoint : unix_endpoints_)
    {
        count += endpoint.used;
    }
    return count;
}

Status SchedulerState::shutdown_endpoint_status() const
{
    const OfdGuard table(ofd_table_);
    if (!resource_drain_report_.first_failure)
    {
        return resource_drain_report_.first_failure;
    }
    if (active_unix_receives_ || active_descriptor_reservations_ || resource_drain_report_.active)
    {
        return Status::busy("shutdown retains a prepared descriptor or endpoint operation");
    }
    // Check endpoints in the same table snapshot as the reservations.
    for (const auto& endpoint : unix_endpoints_)
    {
        if (endpoint.used)
        {
            return Status::busy("shutdown retains a pathname UNIX endpoint");
        }
    }
    return {};
}

Result<i32> SchedulerState::create_unix_socket(
    ProcessResources& resources,
    bool close_on_exec,
    u32 status_flags,
    bool datagram
)
{
    if (status_flags & ~0x0800u)
    {
        return Status::invalid_argument("unsupported UNIX status flags");
    }
    auto reserved = reserve_descriptor_slot(resources);
    if (!reserved)
    {
        return reserved.status().code() == StatusCode::process_file_limit
                   ? Status::process_file_limit("UNIX socket descriptor table is full")
                   : reserved.status();
    }
    auto slot = reserved.value();
    const auto fd = slot.fd;
    auto endpoint = reserve_unix_endpoint();
    if (!endpoint)
    {
        cancel_descriptor_slot(resources, slot);
        return endpoint.status();
    }
    u16 pipe = invalid_description;
    if (datagram)
    {
        if (auto status = claim_pipes({&pipe, 1}); !status)
        {
            cancel_descriptor_slot(resources, slot);
            unclaim_pipe(pipe);
            static_cast<void>(release_unix_endpoint(endpoint.value()));
            return status;
        }
        const PipeGuard guard(pipe_locks_[pipe]);
        pipes_[pipe].datagram = true;
    }
    auto description = allocate_description(
        {.readable = true,
         .writable = true,
         .flags = 2u | status_flags,
         .pipe = pipe,
         .unix_datagram = datagram,
         .unix_endpoint = endpoint.value()}
    );
    if (!description)
    {
        cancel_descriptor_slot(resources, slot);
        unclaim_pipe(pipe);
        static_cast<void>(release_unix_endpoint(endpoint.value()));
        return description.status();
    }
    const auto installed = install_endpoints(resources, {&slot, 1}, std::array{description.value()}, close_on_exec);
    if (!installed)
    {
        cancel_descriptor_slot(resources, slot);
        discard_description(description.value());
        unclaim_pipe(pipe);
        static_cast<void>(release_unix_endpoint(endpoint.value()));
        return installed;
    }
    return fd;
}

Status SchedulerState::validate_unix_bind(u16 description) const
{
    const auto* endpoint = unix_endpoint(description);
    if (!unix_socket_locked(description) || !endpoint)
    {
        return Status::bad_descriptor("bind requires a pathname UNIX socket");
    }
    return endpoint->state == UnixEndpointState::unbound && !endpoint->binding
               ? Status{}
               : Status::invalid_argument("UNIX socket is already bound or connected");
}

Status SchedulerState::reserve_unix_bind(u16 description, std::string_view name)
{
    if (name.size() > 108)
    {
        return Status::overflow("UNIX socket name too long");
    }
    const OfdGuard table(ofd_table_);
    if (auto status = validate_unix_bind(description); !status)
    {
        return status;
    }
    unix_endpoint(description)->state = UnixEndpointState::binding;
    return {};
}

void SchedulerState::cancel_unix_bind(u16 description)
{
    const OfdGuard table(ofd_table_);
    if (auto* endpoint = unix_endpoint(description); endpoint && endpoint->state == UnixEndpointState::binding)
    {
        endpoint->state = UnixEndpointState::unbound;
    }
}

Status SchedulerState::bind_unix_socket(u16 description, fs::SocketPathReference&& binding, std::string_view name)
{
    if (!binding.valid())
    {
        return Status::invalid_argument("UNIX bind has no retained socket identity");
    }
    const OfdGuard table(ofd_table_);
    auto* endpoint = unix_endpoint(description);
    if (!endpoint || endpoint->state != UnixEndpointState::binding)
    {
        return Status::invalid_argument("UNIX pathname bind has no reservation");
    }
    for (const auto& existing : unix_endpoints_)
    {
        if (existing.used && existing.binding && existing.binding->same_identity(binding))
        {
            return Status::already_exists("socket node already has a live UNIX endpoint");
        }
    }
    if (auto status = endpoint->local_name.assign(name); !status)
    {
        return status;
    }
    endpoint->binding.emplace(std::move(binding));
    endpoint->state = UnixEndpointState::bound;
    return {};
}

Status SchedulerState::autobind_locked(UnixEndpoint& endpoint)
{
    std::array<char, 6> bytes{};
    for (usize attempt = 0; attempt <= unix_endpoints_.size(); ++attempt)
    {
        const auto number = next_abstract_++;
        for (usize i = 1; i < bytes.size(); ++i)
        {
            bytes[i] = "0123456789abcdef"[(number >> (4 * (5 - i))) & 15];
        }
        const std::string_view name{bytes.data(), bytes.size()};
        bool taken = false;
        for (const auto& other : unix_endpoints_)
        {
            if (other.used && other.owns_abstract && other.local_name.view() == name)
            {
                taken = true;
                break;
            }
        }
        if (!taken)
        {
            if (auto status = endpoint.local_name.assign(name); !status)
            {
                return status;
            }
            endpoint.owns_abstract = true;
            endpoint.state = UnixEndpointState::bound;
            return {};
        }
    }
    return Status::would_block("abstract names exhausted");
}

Status SchedulerState::bind_unix_abstract(u16 description, std::string_view name)
{
    const OfdGuard table(ofd_table_);
    if (auto status = validate_unix_bind(description); !status)
    {
        return status;
    }
    if (name.empty())
    {
        return autobind_locked(*unix_endpoint(description));
    }
    if (name.front() || name.size() > 108)
    {
        return Status::invalid_argument("invalid abstract address");
    }
    for (const auto& endpoint : unix_endpoints_)
    {
        if (endpoint.used && endpoint.owns_abstract && endpoint.local_name.view() == name
            && open_description(endpoint.description)
            && open_description(endpoint.description)->unix_datagram == open_description(description)->unix_datagram)
        {
            return Status::already_exists("abstract address in use");
        }
    }
    auto* endpoint = unix_endpoint(description);
    if (auto status = endpoint->local_name.assign(name); !status)
    {
        return status;
    }
    endpoint->owns_abstract = true;
    endpoint->state = UnixEndpointState::bound;
    return {};
}

Result<UnixName> SchedulerState::unix_name(u16 description, bool peer) const
{
    const OfdGuard table(ofd_table_);
    if (!unix_socket_locked(description))
    {
        return Status::bad_descriptor("invalid UNIX socket");
    }
    const auto* endpoint = unix_endpoint(description);
    if (!endpoint)
    {
        return UnixName{};
    }
    if (peer && open_description(description)->unix_datagram && endpoint->destination)
    {
        const auto* other = datagram_peer(endpoint->destination);
        return other ? unix_endpoints_[endpoint->destination.slot].local_name : endpoint->peer_name;
    }
    if (peer && endpoint->state != UnixEndpointState::connected)
    {
        return Status::not_found("no peer");
    }
    return peer ? endpoint->peer_name : endpoint->local_name;
}

Result<UnixOptions> SchedulerState::unix_options(
    u16 description,
    std::optional<u32> send,
    std::optional<u32> receive,
    std::optional<bool> pass,
    std::optional<bool> reuse
)
{
    const OfdGuard table(ofd_table_);
    if (!unix_socket_locked(description))
    {
        return Status::bad_descriptor("invalid UNIX socket");
    }
    auto& options = open_description(description)->unix_options;
    if (send)
    {
        options.send_buffer = *send;
    }
    if (receive)
    {
        options.receive_buffer = *receive;
    }
    if (pass)
    {
        options.pass_credentials = *pass;
    }
    if (reuse)
    {
        options.reuse_address = *reuse;
    }
    return options;
}

Status SchedulerState::shutdown_unix(u16 description, u32 how)
{
    if (how > 2)
    {
        return Status::invalid_argument("invalid shutdown direction");
    }
    OwedWakeBatch owed{owed_wakes_};
    std::array<u16, 2> changed{invalid_description, invalid_description};
    bool listener = false;
    {
        const OfdGuard table(ofd_table_);
        if (!unix_socket_locked(description))
        {
            return Status::bad_descriptor("invalid UNIX socket");
        }
        auto* open = open_description(description);
        const auto mask = how + 1;
        open->shutdown_mask |= mask;
        const auto* endpoint = unix_endpoint(description);
        listener = endpoint && endpoint->state == UnixEndpointState::listening && (open->shutdown_mask & 1);
        if (listener)
        {
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), unix_listener_wait_key(description));
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), unix_connect_wait_key(description));
        }
        // Keep the endpoint references until close, including queued rights.
        for (usize i = 0; i < 2; ++i)
        {
            // A datagram socket has no pipe to its peer. Its own pollers still
            // learn that the second half was shut.
            const auto pipe = i && !open->unix_datagram ? open->unix_write_pipe : open->pipe;
            if (!(mask & (1u << i)) || pipe >= pipes_.size())
            {
                continue;
            }
            const PipeGuard guard(pipe_locks_[pipe]);
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), pipe);
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
            pipes_[pipe].shut |= !(i && open->unix_datagram);
            changed[i] = pipe;
        }
    }
    for (auto pipe : changed)
    {
        if (pipe != invalid_description)
        {
            wake_waiters(ThreadWaitReason::pipe_read, pipe);
            wake_waiters(ThreadWaitReason::pipe_write, pipe);
        }
    }
    if (listener)
    {
        wake_waiters(ThreadWaitReason::pipe_read, unix_listener_wait_key(description));
        wake_waiters(ThreadWaitReason::pipe_write, unix_connect_wait_key(description));
    }
    return {};
}

Status SchedulerState::listen_unix_socket(u16 description, usize backlog, UnixPeerCredentials credentials)
{
    bool room = false;
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        auto* endpoint = unix_endpoint(description);
        if (!unix_socket_locked(description) || !endpoint)
        {
            return Status::bad_descriptor("listen requires a pathname UNIX socket");
        }
        if (open_description(description)->unix_datagram)
        {
            return Status::unsupported("datagram socket cannot listen");
        }
        if (endpoint->state != UnixEndpointState::bound && endpoint->state != UnixEndpointState::listening)
        {
            return Status::invalid_argument("UNIX listen requires a bound socket");
        }
        if (!credentials.pid || credentials.pid > static_cast<u64>(__INT32_MAX__))
        {
            return Status::overflow("UNIX peer PID exceeds the signed credential record");
        }
        if (endpoint->state == UnixEndpointState::bound)
        {
            endpoint->listen_credentials = credentials;
        }
        const auto limit = !backlog ? 1 : backlog < max_unix_backlog ? backlog : max_unix_backlog;
        room = endpoint->state == UnixEndpointState::listening && endpoint->pending_count >= endpoint->backlog
               && endpoint->pending_count < limit;
        if (room)
        {
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), unix_connect_wait_key(description));
        }
        endpoint->backlog = limit;
        endpoint->state = UnixEndpointState::listening;
    }
    if (room)
    {
        wake_waiters(ThreadWaitReason::pipe_write, unix_connect_wait_key(description));
    }
    return {};
}

// Last close clears the description before retiring its endpoint.
const OpenFileDescription* SchedulerState::listener_description_locked(const UnixEndpoint& queue) const
{
    const auto* open = open_description(queue.description);
    return open && open->references && unix_endpoint(queue.description) == &queue && !(open->shutdown_mask & 1)
               ? open
               : nullptr;
}

// A datagram association identifies an endpoint generation, never its
// pathname or descriptor slot, either of which may already have a new owner.
const OpenFileDescription* SchedulerState::datagram_peer(UnixEndpointHandle handle) const
{
    if (!handle)
    {
        return nullptr;
    }
    const auto& endpoint = unix_endpoints_[handle.slot];
    if (!endpoint.used || endpoint.generation != handle.generation)
    {
        return nullptr;
    }
    const auto* peer = open_description(endpoint.description);
    return peer && peer->references && peer->unix_endpoint == handle && peer->unix_datagram ? peer : nullptr;
}

Result<UnixEndpointHandle> SchedulerState::datagram_target(
    const fs::SocketPathReference* target,
    std::string_view abstract
) const
{
    for (const auto& endpoint : unix_endpoints_)
    {
        if (endpoint.used
            && (target ? endpoint.binding && endpoint.binding->same_identity(*target)
                       : endpoint.owns_abstract && endpoint.local_name.view() == abstract))
        {
            const auto* peer = listener_description_locked(endpoint);
            if (peer && peer->unix_datagram)
            {
                return peer->unix_endpoint;
            }
            if (peer && target)
            {
                return Status::unsupported("wrong UNIX socket type");
            }
        }
    }
    return Status::connection_refused("UNIX datagram receiver is gone");
}

Status SchedulerState::connect_unix_socket(
    u16 description,
    const fs::SocketPathReference& target,
    UnixPeerCredentials credentials
)
{
    return connect_unix_socket(description, &target, credentials, {});
}

Status SchedulerState::connect_unix_socket(
    u16 description,
    const fs::SocketPathReference* target,
    UnixPeerCredentials credentials,
    std::string_view abstract,
    u64* wait_key
)
{
    if (wait_key)
    {
        *wait_key = 0;
    }
    EpollWakes connected;
    OwedWakeBatch changes{owed_wakes_};
    usize listener_slot{};
    u64 listener_generation{};
    UnixEndpoint *listener = nullptr, *client = nullptr;
    const auto full = [](const UnixEndpoint& queue)
    { return queue.pending_count >= queue.backlog || queue.pending_count == max_unix_backlog; };
    {
        std::optional<OfdGuard> table{std::in_place, ofd_table_};
        const auto rebound = [&]
        {
            link_unix_channels(description, *open_description(description));
            for (auto* node = descriptions_.watches(description); node; node = node->reverse)
            {
                if (!node->entry.disabled)
                {
                    connected.add(open_description(node->owner->description)->desktop, changes);
                    ++node->entry.edge;
                    node->owner->queue(*node);
                }
            }
            table.reset();
            connected.send(*this);
        };
        client = unix_endpoint(description);
        if (!unix_socket_locked(description) || !client)
        {
            return Status::bad_descriptor("connect requires a pathname UNIX socket");
        }
        if (client->state == UnixEndpointState::connected)
        {
            return Status::busy("UNIX socket is already connected");
        }
        if (client->state == UnixEndpointState::binding || client->state == UnixEndpointState::listening)
        {
            return Status::invalid_argument("UNIX socket cannot connect during bind or listen");
        }
        if (!credentials.pid || credentials.pid > static_cast<u64>(__INT32_MAX__))
        {
            return Status::overflow("UNIX peer PID exceeds the signed credential record");
        }
        if (client->state == UnixEndpointState::unbound && open_description(description)->unix_options.pass_credentials)
        {
            if (auto status = autobind_locked(*client); !status)
            {
                return status;
            }
        }
        if (target && !target->valid())
        {
            return Status::not_found("UNIX target identity is no longer retained");
        }

        if (open_description(description)->unix_datagram)
        {
            if (!target && abstract.empty())
            {
                client->destination = {};
                client->peer_name.clear();
                rebound();
                return {};
            }
            auto handle = datagram_target(target, abstract);
            if (!handle)
            {
                return handle.status();
            }
            const auto& peer = unix_endpoints_[handle.value().slot];
            if (peer.destination && peer.destination != open_description(description)->unix_endpoint)
            {
                return Status::permission("UNIX receiver has another peer");
            }
            client->destination = handle.value();
            client->peer_name = peer.local_name;
            rebound();
            return {};
        }
        for (auto& endpoint : unix_endpoints_)
        {
            if (endpoint.used && endpoint.state == UnixEndpointState::listening
                && (target ? endpoint.binding && endpoint.binding->same_identity(*target)
                           : endpoint.owns_abstract && endpoint.local_name.view() == abstract)
                && listener_description_locked(endpoint))
            {
                listener = &endpoint;
                break;
            }
        }
        if (!listener)
        {
            return Status::not_found("socket node has no live UNIX listener");
        }
        if (full(*listener))
        {
            if (wait_key)
            {
                *wait_key = unix_connect_wait_key(listener->description);
            }
            return Status::would_block("UNIX listener backlog is full");
        }
        listener_slot = static_cast<usize>(listener - unix_endpoints_.data());
        listener_generation = listener->generation;
    }
    std::array<u16, 2> buffers{invalid_description, invalid_description};
    if (!claim_pipes(buffers))
    {
        return Status::system_file_limit("UNIX connection needs two stream buffers");
    }
    const auto undo_pipes = [&]
    {
        unclaim_pipe(buffers[0]);
        unclaim_pipe(buffers[1]);
    };
    auto server = reserve_unix_endpoint();
    if (!server)
    {
        undo_pipes();
        return server.status();
    }
    auto child = allocate_description(
        {.readable = true,
         .writable = true,
         .flags = 2u,
         .pipe = buffers[1],
         .unix_write_pipe = buffers[0],
         .unix_endpoint = server.value()}
    );
    if (!child)
    {
        undo_pipes();
        static_cast<void>(release_unix_endpoint(server.value()));
        return child.status();
    }
    u16 listener_description = invalid_description;
    bool filled = false, refused = false;
    OwedWakeBatch owed{owed_wakes_};
    {
        // All fallible admission has completed. Queue ownership is published with
        // both transport endpoints, so data may precede accept without false EOF.
        // The client and listener are checked again under the table lock.
        const OfdGuard table(ofd_table_);
        auto& queue = unix_endpoints_[listener_slot];
        client = unix_endpoint(description);
        const auto* listening = listener_description_locked(queue);
        if (!queue.used || queue.generation != listener_generation || queue.state != UnixEndpointState::listening
            || !listening)
        {
            refused = true;
            listener = nullptr;
        }
        else if (!client || (client->state != UnixEndpointState::unbound && client->state != UnixEndpointState::bound))
        {
            listener = nullptr;
        }
        else if (full(queue)) // Another CPU's connect took the last place.
        {
            if (wait_key)
            {
                *wait_key = unix_connect_wait_key(queue.description);
            }
            filled = true;
            listener = nullptr;
        }
        else
        {
            listener = &queue;
            auto* client_open = open_description(description);
            client_open->pipe = buffers[0];
            client_open->unix_write_pipe = buffers[1];
            count_pipe_endpoints(*client_open, +1);
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), unix_connect_wait_key(description));
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), buffers[1]);
            client->state = UnixEndpointState::connected;
            link_unix_channels(description, *client_open);
            client->peer_credentials = listener->listen_credentials;
            client->peer_name = listener->local_name;
            for (usize i = 0; i < 2; ++i)
            {
                const PipeGuard guard(pipe_locks_[buffers[i]]);
                pipes_[buffers[i]].shut = (client_open->shutdown_mask & (1u << i)) != 0;
            }
            auto* server_endpoint = unix_endpoint(child.value());
            server_endpoint->state = UnixEndpointState::connected;
            server_endpoint->peer_credentials = credentials;
            server_endpoint->local_name = listener->local_name;
            server_endpoint->peer_name = client->local_name;
            auto* server_open = open_description(child.value());
            server_open->unix_options = listening->unix_options;
            server_open->references = 1;
            server_open->unix_queue_references = 1;
            count_pipe_endpoints(*server_open, +1);
            // Publish the wake before the queue count changes.
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), unix_listener_wait_key(listener->description));
            listener->pending[listener->pending_count++] = child.value();
            listener_description = listener->description;
        }
    }
    if (!listener)
    {
        discard_description(child.value());
        static_cast<void>(release_unix_endpoint(server.value()));
        undo_pipes();
        if (refused)
        {
            return Status::not_found("UNIX listener retired during connect");
        }
        if (filled)
        {
            return Status::would_block("UNIX listener backlog is full");
        }
        return Status::busy("UNIX listener or socket changed during connect");
    }
    // A poll on the listener watches this channel (its readiness: pending_count).
    wake_waiters(ThreadWaitReason::pipe_write, buffers[1]);
    wake_waiters(ThreadWaitReason::pipe_read, unix_listener_wait_key(listener_description));
    wake_waiters(ThreadWaitReason::pipe_write, unix_connect_wait_key(description));
    return {};
}

Result<UnixPeerCredentials> SchedulerState::unix_peer_credentials(u16 description) const
{
    const OfdGuard table(ofd_table_);
    if (!unix_socket_locked(description))
    {
        return Status::bad_descriptor("peer credentials require a UNIX socket");
    }
    const auto* endpoint = unix_endpoint(description);
    if (!endpoint)
    {
        return open_description(description)->pair_credentials;
    }
    if (endpoint->state != UnixEndpointState::connected)
    {
        return Status::not_found("UNIX socket has no connected peer");
    }
    return endpoint->peer_credentials;
}

Result<UnixSocketReadiness> SchedulerState::unix_socket_readiness(u16 description, bool linux_stream) const
{
    const OfdGuard table(ofd_table_);
    if (!unix_socket_locked(description))
    {
        return Status::bad_descriptor("readiness requires a UNIX socket");
    }
    const auto* endpoint = unix_endpoint(description);
    if (endpoint && endpoint->state == UnixEndpointState::listening)
    {
        const auto mask = open_description(description)->shutdown_mask;
        return UnixSocketReadiness{
            .listening = true,
            .readable = endpoint->pending_count != 0 || (mask & 1),
            .hangup = mask == 3
        };
    }
    if (endpoint && open_description(description)->unix_datagram)
    {
        const auto* local = open_description(description);
        const auto* remote = datagram_peer(endpoint->destination);
        UnixSocketReadiness state{
            .writable = true,
            .hangup = local->shutdown_mask == 3,
            .incoming = local->pipe,
            .outgoing = remote ? remote->pipe : local->pipe
        };
        {
            const PipeGuard guard(pipe_locks_[local->pipe]);
            state.readable = pipes_[local->pipe].rights_count || pipes_[local->pipe].shut;
        }
        if (remote)
        {
            const PipeGuard guard(pipe_locks_[remote->pipe]);
            const auto& queue = pipes_[remote->pipe];
            state.writable = queue.available() && queue.rights_count < max_unix_records;
        }
        return state;
    }
    if (endpoint && endpoint->state != UnixEndpointState::connected)
    {
        // Linux calls a stream socket without a connection writable and hung up.
        return UnixSocketReadiness{.writable = linux_stream, .hangup = linux_stream};
    }
    const auto* open = open_description(description);
    auto incoming = pipe_readiness(open->pipe);
    if (!incoming)
    {
        return incoming.status();
    }
    auto outgoing = pipe_readiness(open->unix_write_pipe);
    if (!outgoing)
    {
        return outgoing.status();
    }
    return UnixSocketReadiness{
        .readable = incoming.value().buffered || !incoming.value().writers,
        .writable = outgoing.value().readers ? outgoing.value().available != 0 : linux_stream,
        .hangup = !incoming.value().writers && !outgoing.value().readers,
        .error = !linux_stream && !outgoing.value().readers,
        .incoming = open->pipe,
        .outgoing = open->unix_write_pipe
    };
}

Result<UnixAccept> SchedulerState::prepare_unix_accept(
    ProcessResources& resources,
    u16 description,
    bool close_on_exec,
    u32 status_flags
)
{
    if (status_flags & ~0x0800u)
    {
        return Status::invalid_argument("unsupported UNIX accept status flags");
    }
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    i32 missing = -1;
    for (;;)
    {
        if (missing >= 0)
        {
            if (auto status = resources.files.ensure(missing, pipe_pages_, &resources.files_lock); !status)
            {
                return status;
            }
        }
        const FilesGuard files(resources.files_lock.lock());
        const OfdGuard table(ofd_table_);
        auto* endpoint = unix_endpoint(description);
        if (!unix_socket_locked(description) || !endpoint || endpoint->state != UnixEndpointState::listening)
        {
            return Status::invalid_argument("UNIX accept requires a live listener");
        }
        if (!endpoint->pending_count && (open_description(description)->shutdown_mask & 1))
        {
            return Status::invalid_argument("listener shut down");
        }
        if (!endpoint->pending_count)
        {
            return Status::would_block("UNIX listener queue is empty");
        }
        // Another thread is taking the first child; its commit or cancellation
        // wakes the channel for another child or terminal shutdown.
        if (endpoint->accept_token)
        {
            return Status::would_block("UNIX listener child already has a prepared accept");
        }
        if (active_unix_receives_ == ~usize{0} || resources.unix_receive_operations == ~usize{0})
        {
            return Status::overflow("UNIX accept operation count exhausted");
        }
        const i32 fd = resources.files.lowest_free(0, resources.limits.descriptors());
        if (fd >= 0 && !resources.files.entry(fd))
        {
            missing = fd;
            continue;
        }
        if (fd < 0)
        {
            return Status::process_file_limit("UNIX accept descriptor table is full");
        }
        const auto child = endpoint->pending[0];
        if (!canonical_unix_description(child))
        {
            return Status::io_error("UNIX listener child lost its canonical owner");
        }
        if (next_unix_receive_token_ == ~u64{0})
        {
            return Status::overflow("shared descriptor operation token exhausted");
        }
        auto* listener_open = open_description(description);
        auto* child_open = open_description(child);
        if (listener_open->references == ~usize{0} || child_open->references == ~usize{0})
        {
            return Status::overflow("open description reference limit exceeded");
        }
        // Both are live (a listener's description and a canonical child): these
        // holds are plain references, with no first retain.
        const auto token = next_unix_receive_token_++;
        ++listener_open->references;
        ++child_open->references;
        endpoint->accept_token = token;
        resources.files.assign(fd, {.reservation = token});
        ++resources.unix_receive_operations;
        ++active_unix_receives_;
        return UnixAccept{
            *this,
            resources,
            description,
            child,
            listener_open->unix_endpoint,
            token,
            fd,
            close_on_exec,
            status_flags,
            unix_endpoint(child)->peer_credentials
        };
    }
}

void SchedulerState::cancel_unix_accept(UnixAccept& operation)
{
    auto& resources = *operation.resources_;
    const auto listener = operation.listener_, child = operation.child_;
    bool remaining = false;
    {
        const FilesGuard files(resources.files_lock.lock());
        auto* slot = resources.files.entry(operation.fd_);
        if (slot && !slot->used && slot->reservation == operation.token_)
        {
            resources.files.assign(operation.fd_, {});
        }
        const OfdGuard table(ofd_table_);
        if (auto* endpoint = unix_endpoint(listener);
            endpoint && open_description(listener)->unix_endpoint == operation.endpoint_
            && endpoint->accept_token == operation.token_)
        {
            endpoint->accept_token = 0;
            remaining = endpoint->pending_count != 0 || (open_description(listener)->shutdown_mask & 1);
        }
        --resources.unix_receive_operations;
        --active_unix_receives_;
    }
    operation.owner_ = nullptr;
    operation.resources_ = nullptr;
    if (remaining)
    {
        wake_waiters(ThreadWaitReason::pipe_read, unix_listener_wait_key(listener));
    }
    record_resource_failure(release_description(child), -1, child, 0, false);
    record_resource_failure(release_description(listener), -1, listener, 0, false);
}

Result<i32> SchedulerState::commit_unix_accept(UnixAccept& operation)
{
    const auto listener = operation.listener_, child = operation.child_;
    const auto fd = operation.fd_;
    Status failed{};
    bool remaining = false;
    {
        const FilesGuard files(operation.resources_->files_lock.lock());
        const OfdGuard table(ofd_table_);
        auto* endpoint = unix_endpoint(operation.listener_);
        auto* slot = operation.resources_->files.entry(operation.fd_);
        if (!endpoint || open_description(operation.listener_)->unix_endpoint != operation.endpoint_
            || endpoint->state != UnixEndpointState::listening || endpoint->accept_token != operation.token_
            || !endpoint->pending_count || endpoint->pending[0] != operation.child_ || !slot || slot->used
            || slot->reservation != operation.token_ || !canonical_unix_description(operation.child_))
        {
            failed = Status::busy("UNIX accepted child or descriptor reservation became stale");
        }
        else if (auto* open = open_description(child); !open->unix_queue_references)
        {
            failed = Status::io_error("UNIX accept queue lost its ownership classification");
        }
        else
        {
            open->flags = 2u | operation.status_flags_;
            operation.resources_->files.assign(
                fd,
                FileDescriptor{
                    .used = true,
                    .close_on_exec = operation.close_on_exec_,
                    .description = child,
                    .open = open,
                    .installation = operation.token_
                }
            );
            for (usize index = 1; index < endpoint->pending_count; ++index)
            {
                endpoint->pending[index - 1] = endpoint->pending[index];
            }
            endpoint->pending[--endpoint->pending_count] = invalid_description;
            endpoint->accept_token = 0;
            remaining = endpoint->pending_count != 0 || (open_description(listener)->shutdown_mask & 1);
            --open->unix_queue_references;
            --operation.resources_->unix_receive_operations;
            --active_unix_receives_;
        }
    }
    if (!failed)
    {
        cancel_unix_accept(operation);
        return failed;
    }
    operation.owner_ = nullptr;
    operation.resources_ = nullptr;
    // The queue has room for a waiting connect, and a second accept that met
    // this one's token can see a child or the final shutdown.
    wake_waiters(ThreadWaitReason::pipe_write, unix_connect_wait_key(listener));
    if (remaining)
    {
        wake_waiters(ThreadWaitReason::pipe_read, unix_listener_wait_key(listener));
    }
    // The preview's child hold is now the fd hold. Consume the detached queue
    // hold and listener preview only after publication and memory-only changes.
    record_resource_failure(release_description(child), -1, child, 0, false);
    record_resource_failure(release_description(listener), -1, listener, 0, false);
    return fd;
}

Status SchedulerState::release_unix_pending(u16 child)
{
    {
        const OfdGuard table(ofd_table_);
        auto* open = open_description(child);
        if (!open || !open->unix_queue_references)
        {
            return Status::bad_descriptor("UNIX pending queue lost its child owner");
        }
        --open->unix_queue_references;
    }
    return release_description(child);
}

Status SchedulerState::release_unix_endpoint(UnixEndpointHandle handle)
{
    if (!handle)
    {
        return Status::bad_descriptor("invalid UNIX endpoint retirement");
    }
    std::array<u16, max_unix_backlog> children{};
    usize count{};
    std::optional<fs::SocketPathReference> binding;
    Status result{};
    u16 closed_listener = invalid_description;
    {
        const OfdGuard table(ofd_table_);
        auto& endpoint = unix_endpoints_[handle.slot];
        if (!endpoint.used || endpoint.generation != handle.generation)
        {
            return Status::bad_descriptor("stale UNIX endpoint retirement");
        }
        if (endpoint.state == UnixEndpointState::listening)
        {
            closed_listener = endpoint.description;
        }
        children = endpoint.pending;
        count = endpoint.pending_count;
        if (endpoint.binding)
        {
            binding.emplace(std::move(*endpoint.binding));
        }
        endpoint.binding.reset();
        endpoint.used = false;
        endpoint.generation = 0;
        endpoint.description = invalid_description;
        endpoint.pending_count = 0;
        endpoint.pending.fill(invalid_description);
        endpoint.accept_token = 0;
        endpoint.state = UnixEndpointState::unbound;
        endpoint.backlog = 0;
        endpoint.listen_credentials = {};
        endpoint.peer_credentials = {};
        // Remove all queue classifications before any release callback. These
        // detached holds are temporary external collection roots until consumed.
        for (usize index = 0; index < count; ++index)
        {
            auto* open = open_description(children[index]);
            if (!open || !open->unix_queue_references)
            {
                if (result)
                {
                    result = Status::bad_descriptor("UNIX endpoint queue lost child ownership");
                }
            }
            else
            {
                --open->unix_queue_references;
            }
        }
    }
    // Connects that waited for room find no listener and are refused.
    if (closed_listener != invalid_description)
    {
        wake_waiters(ThreadWaitReason::pipe_write, unix_connect_wait_key(closed_listener));
    }
    for (usize index = 0; index < count; ++index)
    {
        const auto released = release_description(children[index]);
        if (result && !released)
        {
            result = released;
        }
    }
    if (binding)
    {
        const auto released = binding->release();
        if (result && !released)
        {
            result = released;
        }
    }
    return result;
}
