#include "ext4/checksum.hpp"
#include "ext4/credits.hpp"
#include "ext4/dirent.hpp"
#include "ext4/latch.hpp"
#include "ext4/metadata_cache.hpp"
#include "inotify.hpp"
#include "lookup_caller.hpp"
#include "mapped_file.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/fs/mode_policy.hpp"
#include "ok/smp/lock.hpp"
#include "path_metrics.hpp"
#include "split_sync.hpp"

#include <new>

namespace ok::fs
{
namespace
{
using ext4_detail::MetadataCache;
namespace credits = ext4_detail::credits;

u16 r16(const std::byte* p)
{
    return std::to_integer<u16>(p[0]) | (std::to_integer<u16>(p[1]) << 8);
}

u32 r32(const std::byte* p)
{
    return r16(p) | (static_cast<u32>(r16(p + 2)) << 16);
}

void w16(std::byte* p, u16 v)
{
    p[0] = std::byte(v);
    p[1] = std::byte(v >> 8);
}

void w32(std::byte* p, u32 v)
{
    w16(p, static_cast<u16>(v));
    w16(p + 2, static_cast<u16>(v >> 16));
}

u32 file_size(const std::byte* p)
{
    return r32(p + 4);
}

constexpr u32 extents_flag = 0x80000;
constexpr u32 index_flag = 0x1000;
constexpr u16 extent_magic = 0xf30a;
constexpr usize fast_symlink_capacity = 60;

u8 directory_type(NodeType type)
{
    return type == NodeType::directory ? 2
           : type == NodeType::symlink ? 7
           : type == NodeType::socket  ? 6
           : type == NodeType::fifo    ? 5
                                       : 1;
}

u16 aligned_entry(usize length)
{
    return static_cast<u16>((8 + length + 3) & ~usize{3});
}

bool valid_name(std::string_view name)
{
    return !name.empty() && name != "." && name != ".." && name.size() <= max_name_length
           && name.find('/') == std::string_view::npos && name.find('\0') == std::string_view::npos;
}

// ext4 names are at most 255 bytes (EXT4_NAME_LEN): longer is ENAMETOOLONG.
Status name_status(std::string_view name, const char* invalid)
{
    if (name.size() > max_name_length)
    {
        return Status::name_too_long("ext4 name exceeds 255 bytes");
    }
    return valid_name(name) ? Status{} : Status::invalid_argument(invalid);
}

Status corrupt()
{
    return Status::io_error("invalid ext4 metadata");
}

// A complete search with no match is successful until the gate holder
// finishes any reclamation owed to concurrent last closes.
Result<Node*> lookup_result(Result<Node*> result)
{
    if (result && !result.value())
    {
        return Status::not_found("ext4 directory entry not found");
    }
    return result;
}

bool power_of(u32 value, u32 base)
{
    while (value > 1 && value % base == 0)
    {
        value /= base;
    }
    return value == 1;
}
} // namespace

// Join before revoking access or taking dirty pages off the VM queue.
// mapped_file excludes new split writers until the caller leaves.
Status Ext4FileSystem::prepare_mapped(const Ext4Node* node)
{
    if (auto status = begin_operation(node); !status)
    {
        return status;
    }
    return finish_operation();
}

Status Ext4FileSystem::begin_operation(const Ext4Node* node, bool mounting, bool names)
{
    OK_PATH_COUNT(operations);
    // The fs_provider gate (smp::ServingGate): a re-entry on the owning CPU is
    // busy; a waiter spins SPINNING and serves its interrupts, since the
    // holder may wait for a device line routed to it. The identity checks
    // run once this CPU holds the gate.
    if (!gate_.enter())
    {
        return Status::busy("ext4 backend operation is active");
    }
    set_cache_busy(true);
    if (checkpoint_.phase != Phase::idle)
    {
        // An explicit barrier already covers an unmapped peer's entire prefix.
        if (auto* ticket = SyncScope::current(node); ticket && ticket->joins < SyncTicket::join_limit)
        {
            bind_checkpoint(*ticket);
            ticket->retry = true;
            set_cache_busy(false);
            if (ticket->barrier && checkpoint_.quiesce && node)
            {
                smp::ScopedSpinLock guard(identity_lock_);
                if (!ready_detached_ && node->fs_ == this
                    && (node->phase_ == Ext4Node::Phase::linked
                        || (node->phase_ == Ext4Node::Phase::detached && node->references_)))
                {
                    ticket->retry = false;
                    OK_PATH_COUNT(group_syncs);
                }
            }
            gate_.leave();
            return Status::would_block("ext4 checkpoint owns the batch");
        }
        // Keep the gate through admission so a fresh checkpoint cannot pass us.
        if (auto status = finish_checkpoint(nullptr); !status)
        {
            return status;
        }
    }
    Status refused{};
    {
        smp::ScopedSpinLock guard(identity_lock_);
        if (mounting)
        {
            if (mounted_)
            {
                refused = Status::busy("ext4 already published; cache reinitialization is forbidden");
            }
        }
        else if (!mounted_)
        {
            refused = Status::not_initialized("ext4 unmounted");
        }
        else if (
            node
            && (node->fs_ != this
                || (node->phase_ != Ext4Node::Phase::linked
                    && !(node->phase_ == Ext4Node::Phase::detached && node->references_)))
        )
        {
            refused = Status::not_found("ext4 node identity is no longer live");
        }
        if (!refused && !mounted_)
        {
            // Nothing to drain on an unmounted filesystem.
            set_cache_busy(false);
            gate_.leave();
            return refused;
        }
    }
    if (!refused)
    {
        // A release may have left a detached node to this holder: drain it.
        const auto finished = finish_operation();
        return finished ? refused : finished;
    }
    if (delayed_.count && !failed_)
    {
        // Place before a rename, unlink or another user of a pending inode
        // can take an inode image across a pressure commit.
        for (usize i = 0; i < delayed_.count; ++i)
        {
            if (names || (node && delayed_.files[i] == node->ino_))
            {
                if (auto status = place_small(); !status)
                {
                    journal_abort();
                    static_cast<void>(finish_operation(false));
                    return io_status(status);
                }
                break;
            }
        }
    }
    undo_begin();
    return {};
}

Status Ext4FileSystem::resume_checkpoint(u64 serial, SyncTicket* ticket)
{
    if (!ticket->draining)
    {
        if (!gate_.try_enter())
        {
            return Status::would_block("ext4 checkpoint in progress");
        }
    }
    else if (auto status = gate_.enter(); !status)
    {
        return status;
    }
    set_cache_busy(true);
    if (checkpoint_.serial != serial || checkpoint_.phase == Phase::idle)
    {
        // A helper finished this generation. Even this short gate hold
        // can owe a last release its detached-inode drain.
        const bool committed = (ticket->mutation || (ticket->barrier && !ticket->retry)) && serial < checkpoint_.serial;
        const bool failed = failed_;
        const auto finished = finish_operation();
        if (committed)
        {
            return {};
        }
        return failed ? Status::io_error("ext4 checkpoint failed") : finished;
    }
    return finish_checkpoint(ticket);
}

Status Ext4FileSystem::finish_checkpoint(SyncTicket* ticket)
{
    auto status = advance_checkpoint(ticket && ticket->draining ? nullptr : ticket);
    const auto finished = finish_operation(status.ok(), nullptr, status && !ticket);
    // Last-close cleanup may fail after the caller's mutation is durable.
    if (status && ticket && ticket->mutation)
    {
        return {};
    }
    return status ? finished : status;
}

Status Ext4FileSystem::drain_detached()
{
    for (;;)
    {
        u32 number{};
        {
            smp::ScopedSpinLock guard(identity_lock_);
            if (!gate_.owned_by_current_cpu())
            {
                return Status::fault("ext4 cleanup lacks operation admission");
            }
            if (!ready_detached_)
            {
                return {};
            }
            OK_PATH_COUNT(detached_slots);
#ifdef OK_EXT4_GATE_MODEL
            ++detached_visits_;
#endif
            if (ready_)
            {
                number = ready_->ino_;
            }
        }
        if (!number)
        {
            return Status::fault("ext4 detached count lost its ready node");
        }
        if (failed_)
        {
            return Status::io_error("ext4 I/O failed; cleanup is quarantined");
        }
        // Reclaiming an inode joins the batch; a full batch commits first.
        Status status{};
        if (durable())
        {
            status = journal_reserve(credits::truncate);
        }
        if (status)
        {
            status = destroy(number);
        }
        if (!status)
        {
            smp::ScopedSpinLock guard(identity_lock_);
            if (!failed_)
            {
                ext4_detail::latch_record.note(ext4_detail::latch_site::drain_detached, status.message());
            }
            failed_ = true;
            return status;
        }
    }
}

Status Ext4FileSystem::finish_operation(bool succeeded, SyncTicket* ticket, bool keep_gate, notify::Change* change)
{
    // Take the queue lock before the identity leaf, only at the gate handoff.
    std::optional<notify::Lock::Guard> notices;
    const auto prepare = [&]
    {
        if (succeeded && change)
        {
            change->announce();
        }
        if (succeeded && change && change->needed())
        {
            notices.emplace(notify::lock);
        }
    };
    const auto open_gate = [this, change, &notices](bool accepted = true)
    {
        if (change)
        {
            listing_ = {};
            pending_removal_ = nullptr;
            if (accepted && notices)
            {
                change->commit_locked();
            }
        }
        notices.reset();
        published_report_ = report_;
        published_report_.next_sequence = journal_.sequence;
        published_report_.write_back = cache_memory_ != nullptr;
        published_report_.staged_blocks = static_cast<u32>(transaction_count_);
        published_report_.cached_pages = static_cast<u32>(cache_account_.used());
        // Suspended writes borrow staged blocks or dirty frames, never a clean page.
        set_cache_busy(false);
        gate_.leave();
    };
    if (checkpoint_.phase != Phase::idle)
    {
        // Undo state and detached nodes still belong to this checkpoint.
        prepare();
        smp::ScopedSpinLock guard(identity_lock_);
        open_gate();
        return {};
    }
    // Undo restores staged metadata since the last checkpoint. Cleanup
    // and the batch policy then run for the operation's successful part.
    if (durable() && !succeeded)
    {
        undo_abort();
    }
    // NamespaceMutation's destructor (an inline in the exported layout.hpp)
    // latches a legacy mount without a Status; name it here, where every
    // operation ends. note() keeps an earlier cause.
    if (failed_ && !durable())
    {
        ext4_detail::latch_record.note(ext4_detail::latch_site::namespace_mutation, "uncommitted namespace mutation");
    }
    // Without batch work an empty ready set is the last word on cleanup.
    if (!failed_ && !transaction_count_ && !report_.dirty_pages && !undo_changed())
    {
        prepare();
        smp::ScopedSpinLock guard(identity_lock_);
        if (!ready_detached_)
        {
            undo_active_ = false;
            if (!keep_gate)
            {
                open_gate();
            }
            return {};
        }
    }
    notices.reset();
    for (;;)
    {
        // A suspended batch already counted its writer. Last-close cleanup starts fresh.
        if (durable() && !undo_active_)
        {
            undo_begin();
        }
        auto status = drain_detached();
        if (status && durable())
        {
            status = batch_finish(ticket);
        }
        // A suspended batch already counted this operation and owns its undo log.
        if (!status && durable() && checkpoint_.phase == Phase::idle)
        {
            journal_abort();
        }
        undo_active_ = false;
        if (failed_ || (!status && checkpoint_.phase == Phase::idle))
        {
            static_cast<void>(nodes_[0].cache_.clear());
        }
        prepare();
        smp::ScopedSpinLock guard(identity_lock_);
        if (!status)
        {
            open_gate(false);
            return status;
        }
        if (ready_detached_)
        {
            notices.reset();
            continue;
        }
        // Release cannot add a ready orphan between this check and flag clear.
        if (!keep_gate)
        {
            open_gate();
        }
        return {};
    }
}

void Ext4FileSystem::detach(Ext4Node& node, notify::Change& change)
{
    smp::ScopedSpinLock guard(identity_lock_);
    change.dead = !node.references_;
    pending_removal_ = &change;
    node.phase_ = Ext4Node::Phase::detached;
    ++detached_;
    node.dequeue();
    if (!node.references_)
    {
        node.enqueue(ready_);
        ++ready_detached_;
    }
}

bool Ext4FileSystem::owns(const Node& target) const
{
    // Node owner is fixed before publication. Identity state is checked under
    // the same memory lock, so a forged filesystem_identity cannot justify a cast.
    smp::ScopedSpinLock guard(identity_lock_);
    const auto bucket = (reinterpret_cast<uptr>(&target) >> 4) % owners_.size();
    for (auto* node = owners_[bucket]; node; node = node->owner_next_)
    {
        if (node == &target)
        {
            return node->phase_ == Ext4Node::Phase::linked
                   || (node->phase_ == Ext4Node::Phase::detached && node->references_);
        }
    }
    return false;
}

Node* Ext4FileSystem::root()
{
    smp::ScopedSpinLock guard(identity_lock_);
    if (!mounted_ || nodes_[0].phase_ != Ext4Node::Phase::linked)
    {
        return nullptr;
    }
    nodes_[0].borrowed_identity_exposed_ = true;
    return &nodes_[0];
}

Status Ext4FileSystem::mount(driver::BlockDevice& device, Ext4MountOptions options)
{
    return operation(nullptr, [&] { return mount_active(device, options); }, true);
}

Status Ext4FileSystem::sync()
{
    if (gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(write_back());
    const auto transfer = write_back() ? mapped::flush(this, mapped::Flush::sync) : Status{};
    const auto barrier = operation(nullptr, [&] { return sync_active(); });
    return transfer ? barrier : transfer;
}

Result<Metadata> Ext4Node::query_metadata() const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return query_metadata_active(); });
}

Result<usize> Ext4Node::read_link(std::span<std::byte> out) const
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    return fs_->operation(
        this,
        [&]() -> Result<usize>
        {
            auto data = fs_->inode(ino_);
            if (!data)
            {
                return data.status();
            }
            auto result = fs_->read_symlink(data.value(), 0, out);
            if (result && !out.empty())
            {
                if (auto status = fs_->access_event(ino_, data.value()); !status)
                {
                    return status;
                }
            }
            return result;
        }
    );
}

Result<FileBuffer> Ext4Node::read(usize offset, usize count) const
{
    Result<FileBuffer> result(std::in_place);
    auto bytes =
        read_chunk(offset, std::span{result.value().data}.first(count < max_file_data ? count : max_file_data));
    if (!bytes)
    {
        return bytes.status();
    }
    result.value().size = bytes.value();
    return result;
}

bool Ext4Node::positioned_range() const
{
    return fs_ && cache_.bound() && fs_->batch_operations_ > 1;
}

Result<usize> Ext4Node::read_chunk(usize offset, std::span<std::byte> out) const
{
    if (out.size() > positioned_bytes)
    {
        out = out.first(positioned_bytes);
    }
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    auto result = fs_->operation(this, [&] { return read_active(offset, out); });
    if (cache_.bound() && result && mapped::operations)
    {
        mapped::operations->read(*this, offset, out.first(result.value()));
    }
    return result;
}

Status Ext4Node::write(usize offset, std::span<const std::byte> input)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    return fs_->operation(this, [&] { return write_active(offset, input); });
}

// The size and the write in one gate operation (atomic O_APPEND).
Result<usize> Ext4Node::append(std::span<const std::byte> input)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    return fs_->operation(
        this,
        [&]() -> Result<usize>
        {
            auto current = query_metadata_active();
            if (!current)
            {
                return current.status();
            }
            const auto offset = current.value().size;
            if (auto status = write_active(offset, input); !status)
            {
                return status;
            }
            return offset;
        }
    );
}

Result<usize> Ext4Node::write_some(usize& offset, std::span<const std::byte> input, bool at_end)
{
    return write_counted(offset, input, at_end, nullptr);
}

Result<usize> Ext4Node::write_counted(
    usize& offset,
    std::span<const std::byte> input,
    bool at_end,
    mapped::Transfer* transfer
)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    if (auto status = fs_->begin_operation(this); !status)
    {
        return status;
    }
    const usize length = transfer ? transfer->size : input.size();
    WritePrefix prefix{.commits = fs_->report_.commits, .transfer = transfer};
    const auto action = [&]() -> Status
    {
        if (at_end)
        {
            auto current = query_metadata_active();
            if (!current)
            {
                return current.status();
            }
            offset = current.value().size;
        }
        return write_active(offset, input, &prefix);
    }();
    // Reclaim may have committed earlier pages even when this fill failed.
    prefix.observe(fs_->report_.commits);
    const auto accepted = fs_->durable() && (fs_->failed_ || fs_->undo_overflow_) ? prefix.visible : prefix.accepted;
    auto* ticket = action || accepted ? SyncScope::current(this) : nullptr;
    if (auto finished = fs_->finish_operation(action.ok(), ticket); !finished)
    {
        if (ticket && ticket->mount)
        {
            ticket->mutation = true;
            ticket->offset = offset;
            ticket->accepted = action ? length : accepted;
            ticket->length = length;
            ticket->committed = prefix.committed;
        }
        else if (prefix.committed)
        {
            return prefix.committed;
        }
        return finished;
    }
    if (!action && !accepted)
    {
        return action;
    }
    return action ? length : accepted;
}

Status Ext4Node::truncate(usize size)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    if (cache_.bound() && mapped::operations)
    {
        if (auto status = fs_->prepare_mapped(this); !status)
        {
            return status;
        }
        if (auto status = mapped::operations->shrink(*this, size); !status)
        {
            return status;
        }
    }
    if (auto status = fs_->begin_operation(this); !status)
    {
        return status;
    }
    auto* ticket = SyncScope::current(this);
    auto result = truncate_active(size);
    if (auto status = fs_->finish_operation(result.ok(), result ? ticket : nullptr); !status && result)
    {
        result = status;
    }
    // A parked owner has already changed the size. Peers may finish its checkpoint.
    if (ticket && ticket->mount)
    {
        ticket->mutation = true;
    }
    if ((result || (ticket && ticket->mutation)) && cache_.bound() && mapped::operations)
    {
        mapped::operations->resized(*this, size);
    }
    return result;
}

Result<Node*> Ext4Node::lookup_child(std::string_view name)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return lookup_result(fs_->operation(this, [&] { return lookup_active(name, false, true); }));
}

Result<Node*> Ext4Node::lookup_child_retained(std::string_view name)
{
    if (name == "..")
    {
        OK_PATH_COUNT(parents);
    }
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return lookup_result(fs_->operation(this, [&] { return lookup_active(name, true, false); }, false, true));
}

template <typename Action>
auto Ext4Node::name_operation(notify::Change& change, Action action, bool retained, bool creating) -> decltype(action())
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    // A device callback cannot wait for a lower-ranked name gate.
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    return fs_->operation(this, action, false, retained, &change, creating);
}

Result<Node*> Ext4Node::create_child(std::string_view name, const InitialNodeAttributes& attributes)
{
    notify::Change change{notify::created, {fs_, ino_}, name, attributes.type == NodeType::directory};
    return name_operation(change, [&] { return create_active(name, attributes, false, {}); }, false, true);
}

Result<Node*> Ext4Node::create_child_retained(std::string_view name, const InitialNodeAttributes& attributes)
{
    return create_child_checked(name, attributes, {});
}

Result<Node*> Ext4Node::create_child_checked(
    std::string_view name,
    const InitialNodeAttributes& attributes,
    const ResolveContext& context
)
{
    notify::Change change{notify::created, {fs_, ino_}, name, attributes.type == NodeType::directory};
    return name_operation(
        change,
        [&]
        {
            auto created = create_active(name, attributes, true, context);
            if (created && context.alias)
            {
                context.alias->self = {fs_, static_cast<Ext4Node*>(created.value())->ino_};
                change.opener = context.alias;
            }
            return created;
        },
        true,
        true
    );
}

Status Ext4Node::create_symlink(std::string_view name, std::string_view target, u32 uid, u32 gid)
{
    return create_symlink_checked(name, target, uid, gid, {});
}

Status Ext4Node::create_symlink_checked(
    std::string_view name,
    std::string_view target,
    u32 uid,
    u32 gid,
    const ResolveContext& context
)
{
    notify::Change change{notify::created, {fs_, ino_}, name};
    return name_operation(change, [&] { return create_symlink_active(name, target, uid, gid, context); });
}

Status Ext4Node::link(std::string_view name, Node& target)
{
    return link_checked(name, target, {});
}

Status Ext4Node::link_checked(std::string_view name, Node& target, const ResolveContext& context)
{
    notify::Change change{notify::created, {fs_, ino_}, name};
    return name_operation(
        change,
        [&]
        {
            auto result = link_active(name, target, context);
            if (result)
            {
                change.source = {fs_, static_cast<Ext4Node&>(target).ino_};
            }
            return result;
        }
    );
}

Status Ext4Node::rename(std::string_view old_name, Node& target, std::string_view new_name)
{
    notify::Change change;
    return name_operation(change, [&] { return rename_active(old_name, target, new_name, change); }).status();
}

Result<bool> Ext4Node::rename_checked(
    std::string_view old_name,
    Node& target,
    std::string_view new_name,
    const RenameCheck& check
)
{
    notify::Change change;
    return name_operation(change, [&] { return rename_active(old_name, target, new_name, change, &check); });
}

Result<PathString> Ext4Node::directory_path(const Node& root) const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return directory_path_active(root); });
}

Status Ext4Node::remove(std::string_view name, bool directory)
{
    return remove_checked(name, directory, {});
}

Status Ext4Node::remove_checked(
    std::string_view name,
    bool directory,
    const ResolveContext& context,
    RemovalCheck* check
)
{
    notify::Change change;
    return name_operation(change, [&] { return remove_active(name, directory, context, check, change); });
}

Status Ext4Node::chmod(u32 mode)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return chmod_active(mode); });
}

ModeChangeResult Ext4Node::change_mode(u32 mode, user::Credentials caller)
{
    if (!fs_)
    {
        return ModeChangeResult::failure(Status::not_found("ext4 node has no owner"));
    }
    return fs_->operation(this, [&] { return change_mode_active(mode, caller); });
}

Status Ext4Node::chown(u32 uid, u32 gid)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return chown_active(uid, gid); });
}

Result<FilesystemStatistics> Ext4Node::filesystem_statistics() const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return fs_->statistics(); });
}

// Every allocation keeps the superblock counters current.
Result<FilesystemStatistics> Ext4FileSystem::statistics() const
{
    Block super{};
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    const auto* s = super.data() + 1024 % block_size_;
    if (r32(s + 12) < delayed_.count)
    {
        return io_status(corrupt());
    }
    const u64 reserved = r32(s + 8), free = r32(s + 12) - delayed_.count;
    return FilesystemStatistics{
        .type = 0xef53,
        .block_size = block_size_,
        .blocks = r32(s + 4),
        .free_blocks = free,
        .available_blocks = free > reserved ? free - reserved : 0,
        .files = r32(s),
        .free_files = r32(s + 16),
        .name_max = max_name_length,
        .read_only = !writable_
    };
}

Status Ext4Node::set_times(TimestampChange access, TimestampChange modification)
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return set_times_active(access, modification); });
}

// Requires maintained timestamps: "now" and the change time come from the
// same realtime event as every other maintained update.
Status Ext4Node::set_times_active(TimestampChange access, TimestampChange modification)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (!fs_->maintained())
    {
        return Status::unsupported("ext4 timestamps are not maintained on this mount");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    if (auto status = fs_->writable(data.value()); !status)
    {
        return status;
    }
    using K = TimestampChange::Kind;
    auto fields = Ext4TimestampFields::change;
    if (access.kind == K::now)
    {
        fields = fields | Ext4TimestampFields::access;
    }
    if (modification.kind == K::now)
    {
        fields = fields | Ext4TimestampFields::modification;
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget target{&data.value(), fields};
    if (auto status = fs_->prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }
    const auto record = std::span<std::byte>{data.value()}.first(fs_->inode_size_);
    if (access.kind == K::value)
    {
        if (auto status = encode_ext4_times(record, Ext4TimestampFields::access, access.seconds, access.nanoseconds);
            !status)
        {
            return status;
        }
    }
    if (modification.kind == K::value)
    {
        if (auto status = encode_ext4_times(
                record,
                Ext4TimestampFields::modification,
                modification.seconds,
                modification.nanoseconds
            );
            !status)
        {
            return status;
        }
    }
    if (auto status = fs_->journal_reserve(1); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_, true);
    if (auto status = fs_->save_inode(ino_, data.value()); !status)
    {
        return status;
    }
    mutation.committed = true;
    return Status::success();
}

// As on Linux since 2.2.13, an ownership change clears set-user-ID, and
// set-group-ID on a group-executable file, for root as well.
ModeChangeResult Ext4Node::change_owner(u32 uid, u32 gid, user::Credentials caller)
{
    if (!fs_)
    {
        return ModeChangeResult::failure(Status::not_found("ext4 node has no owner"));
    }
    if (caller.euid != user::root_uid)
    {
        return ModeChangeResult::failure(Status::permission("ext4 ownership change requires root"));
    }
    return ModeChangeResult::failure(fs_->operation(this, [&] { return chown_active(uid, gid, true); }));
}

Result<DirectoryListing> Ext4Node::list(DirectoryReadIntent intent) const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return list_active(intent); });
}

Result<DirectoryListing> Ext4Node::list_from(usize start, DirectoryReadIntent intent) const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    return fs_->operation(this, [&] { return list_active(intent, start, true); });
}

Status Ext4FileSystem::mount(driver::BlockDevice& device, bool writable)
{
    return mount(device, Ext4MountOptions{writable, Ext4TimestampPolicy::unqualified});
}

Status Ext4FileSystem::mount_active(driver::BlockDevice& device, Ext4MountOptions options)
{
    const bool writable = options.writable;
    if ((options.timestamps != Ext4TimestampPolicy::unqualified && options.timestamps != Ext4TimestampPolicy::maintained
         && options.timestamps != Ext4TimestampPolicy::relatime)
        || (options.timestamps != Ext4TimestampPolicy::unqualified && !writable))
    {
        return Status::invalid_argument("maintained ext4 requires an explicit writable mount");
    }
    if (mounted_)
    {
        return Status::busy("ext4 already mounted");
    }
    if (options.submission && &options.submission->device() != &device)
    {
        return Status::invalid_argument("ext4 submission belongs to another device");
    }
    submission_ = options.submission;
    timestamps_ = options.timestamps;
    const auto geometry = device.geometry();
    if (geometry.block_size != 512 || geometry.block_count < 8)
    {
        return Status::unsupported("ext4 requires 512-byte sectors");
    }
    if (writable && !geometry.writable)
    {
        return Status::denied("block device is read-only");
    }
    const block::PatientDevice disk(&device);
    report_ = {};
    // A journal replay rewrites home metadata; the second pass parses the
    // recovered volume from scratch and must not find more work.
    for (int pass = 0; pass < 2; ++pass)
    {
        device_ = {};
        failed_ = dirty_ = writable_ = false;
        write_sequence_ = 0;
        profile_ = Ext4WriterProfile::none;
        metadata_csum_ = dir_index_ = flex_bg_ = uninit_groups_ = gdt_csum_ = largedir_ = inline_data_ = false;
        orphan_file_ = 0;
        desc_size_ = 32;
        reserved_gdt_ = extra_isize_ = 0;
        journal_ = {};
        transaction_count_ = 0;
        undo_count_ = undo_base_ = 0;
        undo_active_ = undo_overflow_ = false;
        io_ino_ = 0;
        batch_operations_ = 1;
        batch_seconds_ = batch_pending_ = batch_freed_ = 0;
        batch_allocated_ = false;
        blocks_counted_ = false;
        batch_clock_ = clock_known_ = false;
        batch_started_ns_ = clock_ns_ = 0;
        cache_memory_ = nullptr;
        std::array<std::byte, 1024> super{};
        if (auto status = io_status(disk.read_blocks(2, super)); !status.ok())
        {
            return status;
        }
        const auto* s = super.data();
        if (r16(s + 56) != 0xef53 || r32(s + 24) > 2)
        {
            return Status::invalid_argument("unsupported ext4 superblock");
        }
        const bool journalled = (r32(s + 92) & 4u) != 0;
        // The bytes on disk stay as they are until the evidence is complete.
        bool flag_torn = false, home_torn = false;
        if (journalled)
        {
            const u32 stored = r32(s + ext4_detail::superblock_checksum_offset);
            if (!pass && (r32(s + 100) & 0x400u) && ext4_detail::superblock_checksum(s) != stored)
            {
                flag_torn = ext4_detail::settle_recovery_flag(super.data());
                // Home writes run with the flag set, and only then is there a log to ask.
                home_torn = !flag_torn && writable && (r32(s + 96) & 4u);
            }
            if (home_torn)
            {
                w32(super.data() + ext4_detail::superblock_checksum_offset, ext4_detail::superblock_checksum(s));
            }
            if (auto status = admit_durable(s, writable); !status)
            {
                return status;
            }
            w32(super.data() + ext4_detail::superblock_checksum_offset, stored);
            if (flag_torn && !writable)
            {
                return Status::denied("ext4 superblock repair needs a writable mount");
            }
        }
        else
        {
            // No journal replay, metadata checksums, 64-bit descriptors, bigalloc,
            // inline data, encryption or indexed directories in this first writer.
            if (r32(s + 96) != 0x42u || (r32(s + 100) & ~3u) || r32(s + 92) || r16(s + 206) || r32(s + 72))
            {
                return Status::unsupported("unsupported ext4 feature set");
            }
            profile_ = Ext4WriterProfile::legacy;
        }
        if (r16(s + 58) != 1)
        {
            return Status::denied("ext4 requires a clean filesystem; run offline fsck");
        }
        block_size_ = 1024u << r32(s + 24);
        queue_ = device.block_queue();
        limits_ = queue_ ? queue_->limits() : driver::BlockLimits{};
        if (!limits_.depth || limits_.bytes < block_size_)
        {
            queue_ = nullptr;
        }
        blocks_ = r32(s + 4);
        inodes_ = r32(s);
        first_data_ = r32(s + 20);
        blocks_per_group_ = r32(s + 32);
        inodes_per_group_ = r32(s + 40);
        inode_size_ = r16(s + 88);
        first_inode_ = r32(s + 84);
        if (blocks_ <= first_data_ || !inodes_ || !blocks_per_group_ || !inodes_per_group_
            || blocks_per_group_ > block_size_ * 8 || inodes_per_group_ > block_size_ * 8
            || (inode_size_ != 128 && inode_size_ != 256) || first_inode_ < 11 || first_inode_ > inodes_
            || static_cast<u64>(blocks_) * (block_size_ / 512) > geometry.block_count
            || first_data_ != (block_size_ == 1024 ? 1u : 0u))
        {
            return io_status(corrupt());
        }
        if (r32(s + 12) > blocks_ - first_data_ || r32(s + 16) > inodes_ || r32(s + 28) != r32(s + 24))
        {
            return io_status(corrupt());
        }
        groups_ = (blocks_ - first_data_ - 1) / blocks_per_group_ + 1;
        if (!durable())
        {
            desc_size_ = 32;
        }
        desc_blocks_ = static_cast<u32>((static_cast<u64>(groups_) * desc_size_ + block_size_ - 1) / block_size_);
        if ((!durable() && (groups_ > 32 || desc_blocks_ != 1)) || groups_ > max_groups
            || (inodes_ - 1) / inodes_per_group_ + 1 != groups_)
        {
            return Status::unsupported("ext4 group limit exceeded");
        }
        if (durable()
            && (inodes_per_group_ % 8 || reserved_gdt_ > block_size_ / 4
                || static_cast<u64>(inodes_per_group_) * groups_ != inodes_))
        {
            return io_status(corrupt());
        }
        if (writable)
        {
            if (auto status = io_status(disk.flush()); !status.ok())
            {
                return status;
            }
        }
        device_ = disk;
        writable_ = writable;
        Block descriptors{};
        for (u32 group = 0; group < groups_; ++group)
        {
            auto& layout = group_layout_[group];
            layout.begin = first_data_ + group * blocks_per_group_;
            layout.end = blocks_ - layout.begin < blocks_per_group_ ? blocks_ : layout.begin + blocks_per_group_;
            layout.superblock = !(r32(s + 100) & 1) || group == 0 || group == 1 || power_of(group, 3)
                                || power_of(group, 5) || power_of(group, 7);
        }
        for (u32 group = 0; group < groups_; ++group)
        {
            if (!group || !descriptor_offset(group))
            {
                if (auto status = read_block(descriptor_block(group), descriptors); !status.ok())
                {
                    return status;
                }
            }
            const auto* d = descriptors.data() + descriptor_offset(group);
            auto& layout = group_layout_[group];
            // 64-byte descriptors: every high half must be zero (below 2^32
            // blocks and 2^16 per-group counts).
            if (desc_size_ == 64
                && (r32(d + 0x20) || r32(d + 0x24) || r32(d + 0x28) || r16(d + 0x2c) || r16(d + 0x2e) || r16(d + 0x30)
                    || r16(d + 0x32)))
            {
                return Status::unsupported("ext4 descriptor beyond 32-bit block numbers");
            }
            layout.block_bitmap = r32(d);
            layout.inode_bitmap = r32(d + 4);
            layout.table = r32(d + 8);
            layout.table_blocks =
                static_cast<u32>((static_cast<u64>(inodes_per_group_) * inode_size_ + block_size_ - 1) / block_size_);
            // Group metadata lives in its own group, or anywhere with flex_bg.
            const auto first =
                flex_bg_ ? first_data_ + 1 + desc_blocks_ : layout.begin + (layout.superblock ? 1 + desc_blocks_ : 0);
            const auto end = flex_bg_ ? blocks_ : layout.end;
            const u16 flags = r16(d + 18);
            const u16 allowed = uninit_groups_ ? 7u : 4u;
            if (layout.block_bitmap < first || layout.block_bitmap >= end || layout.inode_bitmap < first
                || layout.inode_bitmap >= end || layout.block_bitmap == layout.inode_bitmap || layout.table < first
                || layout.table >= end || layout.table_blocks > end - layout.table
                || (layout.block_bitmap >= layout.table && layout.block_bitmap - layout.table < layout.table_blocks)
                || (layout.inode_bitmap >= layout.table && layout.inode_bitmap - layout.table < layout.table_blocks)
                || r16(d + 12) > layout.end - layout.begin || r16(d + 14) > inodes_per_group_
                || r16(d + 16) > inodes_per_group_ - r16(d + 14) || (flags & ~allowed))
            {
                return io_status(corrupt());
            }
            if (durable())
            {
                if ((metadata_csum_ || gdt_csum_) && group_checksum(group, d) != r16(d + 30))
                {
                    return Status::io_error("ext4 group descriptor checksum mismatch");
                }
                // Uninitialised inode tables are never allocated from.
                if ((flags & 1u) && r16(d + 14) != inodes_per_group_)
                {
                    return io_status(corrupt());
                }
                if (r16(d + 28) > inodes_per_group_)
                {
                    return io_status(corrupt());
                }
            }
        }
        if (durable())
        {
            // Metadata of every group must avoid every group's superblock area.
            for (u32 group = 0; group < groups_; ++group)
            {
                const auto& layout = group_layout_[group];
                for (u32 other = 0; other < groups_; ++other)
                {
                    const auto& meta = group_layout_[other];
                    const u32 reserved = meta.superblock ? 1u + desc_blocks_ + reserved_gdt_ : 0u;
                    const auto inside = [&](u32 block, u32 count)
                    { return block < meta.begin + reserved && meta.begin < block + count; };
                    if (reserved
                        && (inside(layout.block_bitmap, 1) || inside(layout.inode_bitmap, 1)
                            || inside(layout.table, layout.table_blocks)))
                    {
                        return io_status(corrupt());
                    }
                }
            }
            if (auto status = load_journal(); !status)
            {
                return status;
            }
            if (flag_torn)
            {
                // One sector goes back, so another cut leaves either version.
                if (auto status = io_status(disk.write_blocks(2, std::span{super}.first(512))); !status)
                {
                    return status;
                }
                if (auto status = io_status(disk.flush()); !status)
                {
                    return status;
                }
            }
            if (r32(s + 96) & 4u)
            {
                if (pass)
                {
                    return Status::io_error("ext4 journal recovery did not complete");
                }
                if (!writable)
                {
                    return Status::denied("ext4 journal needs recovery; mount writable to replay it");
                }
                if (auto status = recover_journal(home_torn ? s : nullptr); !status)
                {
                    return status;
                }
                continue;
            }
            journal_.recover_on_disk = false;
        }
        break;
    }
    auto root_inode = inode(2);
    if (!root_inode || (r16(root_inode.value().data()) & mode_type_mask) != mode_directory)
    {
        return io_status(corrupt());
    }
    if (durable() && writable)
    {
        // Wipe a stale log (needs_recovery clear, as Linux does) and reclaim
        // inodes left on the orphan list by an interrupted session.
        if (!journal_.empty_on_disk)
        {
            if (auto status = journal_quiesce(); !status)
            {
                return status;
            }
        }
        if (auto status = reclaim_orphans(); !status)
        {
            return status;
        }
        if (auto status = reclaim_orphan_file(); !status)
        {
            return status;
        }
        if (auto status = sync_free_counts(); !status)
        {
            return status;
        }
    }
    if (maintained())
    {
        if (auto status = this->writable(root_inode.value()); !status)
        {
            return status;
        }
        TimestampEvent event;
        const TimestampTarget target{&root_inode.value(), Ext4TimestampFields::all};
        if (auto status = prepare_event(event, {&target, 1}); !status)
        {
            return status;
        }
    }
    if (durable() && writable)
    {
        batch_operations_ = options.batch_operations ? options.batch_operations : 1;
        batch_seconds_ = options.batch_seconds;
        // Exposing a cache also admits shared mappings. Every dirty page must fit.
        if (options.page_memory && journal_reserve(credits::write(4096 / block_size_, inline_data_)))
        {
            static_cast<void>(cache_bind(options.page_memory, options.cache_pages));
        }
    }
    report_.profile = profile_;
    report_.metadata_csum = metadata_csum_;
    report_.dir_index = dir_index_;
    report_.journal_checksum_v3 = journal_.csum_v3 || journal_.upgrade;
    report_.journal_blocks = journal_.last;
    report_.next_sequence = journal_.sequence;
    nodes_.memory = options.page_memory ? options.page_memory : storage_page_memory();
    if (nodes_.memory)
    {
        const auto frames = nodes_.memory->frames().total_frames();
        static_cast<void>(nodes_.bytes.set_limit((1 + frames / 64) * NodeTable::page_bytes));
    }
    {
        smp::ScopedSpinLock guard(identity_lock_);
        for (usize i = nodes_.local.size(); i; --i)
        {
            add_slot(nodes_[i - 1], i > NodeTable::ordinary);
        }
        static_cast<void>(nodes_[0].name_.assign("/"));
        publish_locked(nodes_[0], 2);
        nodes_[0].borrowed_identity_exposed_ = true;
        mounted_ = true;
    }
    if (durable())
    {
        holder_.join([](void* mount) { static_cast<Ext4FileSystem*>(mount)->poll_for_peer(); }, this);
        // One mount per object: the provider identity names the session.
        static u64 sessions{};
        if (auto status = root_retention_.bind(&nodes_[0], this, ++sessions, 1); !status)
        {
            return status;
        }
    }
    return Status::success();
}

Result<MountedRootReference> Ext4FileSystem::retain_root()
{
    if (!durable())
    {
        return Status::unsupported("ext4 owned root references need the durable profile");
    }
    {
        smp::ScopedSpinLock guard(identity_lock_);
        if (!mounted_ || published_report_.frozen)
        {
            return Status::not_initialized("ext4 root is not mounted or is sealed");
        }
        nodes_[0].borrowed_identity_exposed_ = true;
    }
    return root_retention_.issue();
}

Status Ext4FileSystem::seal_admission()
{
    const Ext4Node* held{};
    u32 references{};
    {
        smp::ScopedSpinLock guard(identity_lock_);
        for (usize i = 0; detached_ && i < nodes_.size(); ++i)
        {
            const auto& node = nodes_[i];
            if (node.phase_ == Ext4Node::Phase::detached && node.references_)
            {
                held = &node;
                references = node.references_;
                break;
            }
        }
        if (detached_ && !held)
        {
            return Status::busy("ext4 detached inode pending cleanup");
        }
    }
    if (!held)
    {
        return root_retention_.begin_drain();
    }
    // The gate protects the name until return. Status needs a longer-lived copy.
    auto& text = seal_refusal_;
    const auto number = [&](u32 value)
    {
        char digits[10];
        usize start = sizeof(digits);
        do
        {
            digits[--start] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value);
        static_cast<void>(text.append({digits + start, sizeof(digits) - start}));
    };
    static_cast<void>(text.assign("ext4 detached inode="));
    number(held->ino_);
    static_cast<void>(text.append(" refs="));
    number(references);
    static_cast<void>(text.append(" file=\""));
    for (const char c : held->name())
    {
        const char shown = c == '"' ? '\'' : (c > 0 && c < ' ') || c == 0x7f ? ' ' : c;
        static_cast<void>(text.append(shown));
    }
    static_cast<void>(text.append('"'));
    return Status::busy(text.view());
}

Status Ext4FileSystem::freeze_clean()
{
    if (gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(write_back());
    const auto transfer = write_back() ? mapped::flush(this, mapped::Flush::seal) : Status{};
    const auto sealed = operation(
        nullptr,
        [&]() -> Status
        {
            if (!durable() || !writable_)
            {
                return Status::unsupported("ext4 clean seal needs a writable durable mount");
            }
            if (!transfer || failed_)
            {
                return sync_active();
            }
            if (auto status = drain_detached(); !status)
            {
                return status;
            }
            // Last close still needs writable admission.
            const auto admission = seal_admission();
            auto barrier = sync_active();
            if (barrier && admission && report_.data_lost)
            {
                // The volume is consistent but not what userland wrote: the
                // next mount goes through recovery, as after a power cut.
                barrier = set_recovery_flag(true);
            }
            // A failed disk is final: a file that is still open must not hide it.
            if (!barrier && (admission || failed_))
            {
                root_retention_.stop_admission();
                return barrier;
            }
            if (!admission)
            {
                return admission;
            }
            writable_ = false;
            static_cast<void>(nodes_[0].cache_.clear());
            report_.frozen = true;
            return Status::success();
        }
    );
    return transfer || sealed.code() == StatusCode::io_error ? sealed : transfer;
}

Ext4DurableReport Ext4FileSystem::durable_report() const
{
    smp::ScopedSpinLock guard(identity_lock_);
    return published_report_;
}

Status Ext4FileSystem::commit_due(u64 now_ns)
{
    if (gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(write_back());
    if (write_back() && mapped::operations)
    {
        if (auto status = prepare_mapped(nullptr); !status)
        {
            return status;
        }
        if (auto status = mapped::flush(this, mapped::Flush::background); !status)
        {
            return status;
        }
    }
    return operation(
        nullptr,
        [&]() -> Status
        {
            if (!durable() || !writable_)
            {
                return Status::success();
            }
            // Reclaim even on a quiet mount.
            MetadataCache::reclaim(nodes_[0].cache_, cache_memory_);
            clock_ns_ = now_ns;
            clock_known_ = true;
            if (lazy_pending_ && !lazy_started_)
            {
                lazy_started_ = now_ns;
            }
            const bool expired =
                lazy_pending_ && now_ns >= lazy_started_ && now_ns - lazy_started_ >= 86'400'000'000'000ULL;
            if (!batch_pending_ && !report_.dirty_pages && !expired)
            {
                return Status::success();
            }
            if (!batch_clock_)
            {
                batch_clock_ = true;
                batch_started_ns_ = now_ns;
            }
            const bool pressure =
                write_back() && report_.dirty_pages
                && (report_.dirty_pages * 4 >= cache_account_.limit() || cache_pressure()
                    || (memory::pressure_enabled && cache_memory_
                        && cache_memory_->frames().counters.writeback.load(std::memory_order_acquire)));
            if (!batch_due() && !pressure && !expired)
            {
                return Status::success();
            }
            return data_flush(SyncScope::take(nullptr));
        }
    );
}

// Every node operation, write-back through the per-node FilePageCache
// included, runs inside the filesystem's fs_provider gate; the cache's frames
// and slab entries come from the kernel allocators under their own frame and
// slab locks. So a free syscall may call read, write and sync without the BKL.
bool Ext4Node::concurrent_io() const
{
    return true;
}

Status Ext4FileSystem::validate_times(const Inode& record, FileAttributes* times) const
{
    OK_PATH_COUNT(time_decodes);
    FileAttributes discarded;
    return io_status(
        decode_ext4_times(std::span<const std::byte>{record}.first(inode_size_), times ? *times : discarded)
    );
}

Status Ext4FileSystem::apply_event(const TimestampEvent& event, Inode& record, Ext4TimestampFields fields) const
{
    if (!event.active)
    {
        return Status::success();
    }
    return encode_ext4_times(
        std::span<std::byte>{record}.first(inode_size_),
        fields,
        event.sample.value.seconds,
        event.sample.value.nanoseconds
    );
}

Status Ext4FileSystem::prepare_event(
    TimestampEvent& event,
    std::span<const TimestampTarget> targets,
    const FileAttributes* relative
)
{
    event = {};
    if (!maintained())
    {
        return Status::success();
    }
    if (failed_)
    {
        return Status::io_error("maintained ext4 is quarantined");
    }
    if (!writable_ || targets.empty() || targets.size() > 4)
    {
        return Status::invalid_argument("invalid maintained ext4 event");
    }
    std::array<Inode, 4> staged;
    for (usize i = 0; i < targets.size(); ++i)
    {
        if (!targets[i].initialized)
        {
            if (auto status = validate_times(*targets[i].record); !status)
            {
                return status;
            }
        }
        if (targets.size() > 1)
        {
            staged[i] = *targets[i].record;
        }
    }
    auto sample = arch::realtime_sample();
    if (!sample)
    {
        return Status::io_error("maintained ext4 requires an active realtime clock");
    }
    const auto& value = sample.value();
    if (value.value.nanoseconds >= time::nanoseconds_per_second || !value.wall_generation || !value.monotonic.generation
        || (value.origin != time::RealtimeOrigin::boot_rtc
            && value.origin != time::RealtimeOrigin::administrator_software))
    {
        return Status::io_error("invalid active realtime sample");
    }
    event.sample = value;
    if (relative)
    {
        const auto& at = relative->access;
        const auto newer = [&](const EpochTimestamp& other)
        { return at.seconds > other.seconds || (at.seconds == other.seconds && at.nanoseconds > other.nanoseconds); };
        const auto& now = event.sample.value;
        if ((newer(relative->modification) && newer(relative->change) && now.seconds < at.seconds + 86400)
            || (now.seconds == at.seconds && now.nanoseconds == at.nanoseconds))
        {
            return {};
        }
    }
    event.active = true;
    // Encoding validates every field before its first store.
    if (targets.size() == 1)
    {
        const auto status = apply_event(event, *targets[0].record, targets[0].fields);
        event.active = status.ok();
        return status;
    }
    for (usize i = 0; i < targets.size(); ++i)
    {
        if (auto status = apply_event(event, staged[i], targets[i].fields); !status)
        {
            event.active = false;
            return status;
        }
    }
    for (usize i = 0; i < targets.size(); ++i)
    {
        *targets[i].record = staged[i];
    }
    return Status::success();
}

Status Ext4FileSystem::access_event(u32 ino, Inode& record, const FileAttributes* times)
{
    if (!maintained())
    {
        return Status::success();
    }
    if (auto status = writable(record); !status)
    {
        return status;
    }
    FileAttributes decoded;
    if (timestamps_ == Ext4TimestampPolicy::relatime && !times)
    {
        if (auto status = validate_times(record, &decoded); !status)
        {
            return status;
        }
        times = &decoded;
    }
    TimestampEvent event;
    // inode() validated the record under this same gate.
    const TimestampTarget target{&record, Ext4TimestampFields::access, true};
    if (auto status = prepare_event(event, {&target, 1}, times); !status)
    {
        return status;
    }
    if (!event.active)
    {
        return {};
    }
    if (auto status = journal_reserve(1); !status)
    {
        return status;
    }
    const bool first = undo_active_ && !undo_changed();
    NamespaceMutation mutation(*this);
    if (auto status = save_inode(ino, record); !status)
    {
        return status;
    }
    if (durable() && timestamps_ == Ext4TimestampPolicy::relatime && !lazy_pending_)
    {
        lazy_pending_ = true;
        lazy_started_ = clock_known_ ? clock_ns_ : 0;
    }
    mutation.committed = true;
    // The operation changed nothing but an access time, unless it goes on.
    undo_access_ = first && !undo_mutated_;
    undo_access_count_ = transaction_count_;
    undo_access_saved_ = undo_count_;
    return Status::success();
}

Result<u32> Ext4FileSystem::available_number(bool is_inode, u32 after) const
{
    for (u32 group = 0; group < groups_; ++group)
    {
        Block buffer{};
        if (auto status = read_block(descriptor_block(group), buffer); !status)
        {
            return status;
        }
        const auto* descriptor = buffer.data() + descriptor_offset(group);
        if (!r16(descriptor + (is_inode ? 14 : 12)))
        {
            continue;
        }
        const auto bitmap = r32(descriptor + (is_inode ? 4 : 0));
        if (auto status = read_block(bitmap, buffer); !status)
        {
            return status;
        }
        const auto per = is_inode ? inodes_per_group_ : blocks_per_group_;
        const auto base = is_inode ? group * per + 1 : first_data_ + group * per;
        const auto total = is_inode ? inodes_ + 1 : blocks_;
        for (u32 bit = 0; bit < per && base + bit < total; ++bit)
        {
            const auto number = base + bit;
            if (number <= after || (is_inode && number < first_inode_))
            {
                continue;
            }
            if (std::to_integer<u8>(buffer[bit / 8]) & (1u << (bit % 8)))
            {
                continue;
            }
            if (!is_inode && !data_block(number))
            {
                return io_status(corrupt());
            }
            return number;
        }
    }
    return Status::no_space("ext4 allocation exhausted");
}

Result<u32> Ext4FileSystem::preflight_insert(const Inode& directory, std::string_view name, u32 after)
{
    // An inline directory becomes one block on its first insert.
    if (is_inline(directory))
    {
        return u32{0};
    }
    const auto size = file_size(directory.data());
    if (size % block_size_)
    {
        return io_status(corrupt());
    }
    for (u32 logical = 0; logical < size / block_size_; ++logical)
    {
        auto physical = map(directory, logical);
        if (!physical)
        {
            return physical.status();
        }
        if (!physical.value())
        {
            return io_status(corrupt());
        }
        Block block{};
        if (auto status = read_block(physical.value(), block); !status)
        {
            return status;
        }
        for (u32 offset = 0; offset < block_size_;)
        {
            if (block_size_ - offset < 8)
            {
                return io_status(corrupt());
            }
            const auto* entry = block.data() + offset;
            const auto length = r16(entry + 4);
            const auto name_length = std::to_integer<u8>(entry[6]);
            if (length < 8 || length % 4 || length > block_size_ - offset || name_length > length - 8)
            {
                return io_status(corrupt());
            }
            const auto used = r32(entry) ? aligned_entry(name_length) : 0;
            if (length - used >= aligned_entry(name.size()))
            {
                return u32{0};
            }
            offset += length;
        }
    }
    if (size > 0xffffffffu - block_size_)
    {
        return Status::no_space("ext4 directory size capacity exceeded");
    }
    auto available = available_number(false, after);
    if (!available)
    {
        return available.status();
    }
    auto staged = directory;
    if (auto status = append(staged, size / block_size_, available.value()); !status)
    {
        return status;
    }
    return available.value();
}

Status Ext4FileSystem::preflight_write(const Inode& record, usize offset, usize count)
{
    auto staged = record;
    u32 after = 0;
    for (usize done = 0; done < count;)
    {
        const auto position = offset + done;
        const auto logical = static_cast<u32>(position / block_size_);
        auto physical = map(staged, logical);
        if (!physical)
        {
            return physical.status();
        }
        if (!physical.value())
        {
            auto available = available_number(false, after);
            if (!available)
            {
                return available.status();
            }
            after = available.value();
            if (auto status = append(staged, logical, after); !status)
            {
                return status;
            }
        }
        const auto remaining = block_size_ - position % block_size_;
        done += remaining < count - done ? remaining : count - done;
        if (offset + done > file_size(staged.data()))
        {
            w32(staged.data() + 4, static_cast<u32>(offset + done));
        }
    }
    return Status::success();
}

Status Ext4FileSystem::io_status(Status status) const
{
    if (!status.ok())
    {
        if (!failed_)
        {
            ext4_detail::latch_record.note(ext4_detail::latch_site::io_status, status.message());
        }
        failed_ = true;
        return Status::io_error(status.message());
    }
    return status;
}

bool Ext4FileSystem::data_block(u32 block) const
{
    return data_range(block, 1);
}

bool Ext4FileSystem::data_range(u32 first, u32 count) const
{
    if (!count || first < first_data_ || first >= blocks_ || count > blocks_ - first)
    {
        return false;
    }
    const auto end = first + count;
    if (durable())
    {
        // flex_bg places group metadata anywhere, and resize_inode reserves
        // descriptor growth blocks after each superblock copy.
        for (u32 group = 0; group < groups_; ++group)
        {
            const auto& layout = group_layout_[group];
            if ((layout.superblock && first < layout.begin + 1 + desc_blocks_ + reserved_gdt_ && layout.begin < end)
                || (layout.block_bitmap >= first && layout.block_bitmap < end)
                || (layout.inode_bitmap >= first && layout.inode_bitmap < end)
                || (first < layout.table + layout.table_blocks && layout.table < end))
            {
                return false;
            }
        }
        return true;
    }
    for (u32 group = (first - first_data_) / blocks_per_group_; group < groups_ && group_layout_[group].begin < end;
         ++group)
    {
        const auto& layout = group_layout_[group];
        if ((layout.superblock && first < layout.begin + 2)
            || (layout.block_bitmap >= first && layout.block_bitmap < end)
            || (layout.inode_bitmap >= first && layout.inode_bitmap < end)
            || (first < layout.table + layout.table_blocks && layout.table < end))
        {
            return false;
        }
    }
    return true;
}

void Ext4FileSystem::restore_dirty_marker(std::array<std::byte, 1024>& super)
{
    // A failed clean-marker write/flush may have reached the device partially.
    // Quarantine the mount and make a best-effort durable dirty-marker repair.
    // A permanently failed medium cannot promise persistence of this repair.
    // Its callers latched through io_status first; this only backs that up.
    if (!failed_)
    {
        ext4_detail::latch_record.note(ext4_detail::latch_site::clean_marker, "ext4 clean marker write failed");
    }
    failed_ = true;
    dirty_ = true;
    w16(super.data() + 58, 0);
    static_cast<void>(device_->write_blocks(2, super));
    static_cast<void>(device_->flush());
}

Status Ext4FileSystem::sync_active(SyncTicket* ticket)
{
    if (auto status = drain_detached(); !status)
    {
        return status;
    }
    if (failed_)
    {
        return Status::io_error("ext4 I/O failed; offline fsck required");
    }
    if (!device_)
    {
        return Status::not_initialized("ext4 unmounted");
    }
    // An empty journal can still have open orphans to recover.
    if (durable())
    {
        return writable_ ? journal_quiesce(ticket) : Status::success();
    }
    if (auto status = io_status(device_->flush()); !status.ok())
    {
        return status;
    }
    if (!dirty_)
    {
        return Status::success();
    }
    // An unlinked open inode remains allocated. Keep the volume unclean until
    // its last description closes, so an interrupted session requires fsck.
    {
        smp::ScopedSpinLock guard(identity_lock_);
        if (detached_)
        {
            return Status::success();
        }
    }
    std::array<std::byte, 1024> super{};
    if (auto status = io_status(device_->read_blocks(2, super)); !status.ok())
    {
        return status;
    }
    w16(super.data() + 58, 1);
    if (auto status = io_status(device_->write_blocks(2, super)); !status.ok())
    {
        restore_dirty_marker(super);
        return status;
    }
    if (auto status = io_status(device_->flush()); !status.ok())
    {
        restore_dirty_marker(super);
        return status;
    }
    dirty_ = false;
    return Status::success();
}

Status Ext4FileSystem::read_block(u32 block, Block& out) const
{
    if (!device_ || block >= blocks_)
    {
        return io_status(corrupt());
    }
    if (const auto slot = transaction_slot(block); slot < transaction_count_)
    {
        bulk::copy(out.data(), transaction_data_[slot].data(), block_size_);
        return Status::success();
    }
    return io_status(device_->read_blocks(static_cast<u64>(block) * (block_size_ / 512), {out.data(), block_size_}));
}

Status Ext4FileSystem::check_data_write(u32 block)
{
    MetadataCache::forget(nodes_[0].cache_, block);
    if (failed_)
    {
        return Status::io_error("ext4 I/O failed; further writes disabled");
    }
    if (!writable_)
    {
        return Status::denied("ext4 mounted read-only");
    }
    if (!device_ || !data_block(block) || transaction_slot(block) < transaction_count_)
    {
        return io_status(corrupt());
    }
    return {};
}

Status Ext4FileSystem::write_data_block(u32 block, const Block& data)
{
    if (!durable())
    {
        return write_block(block, data);
    }
    if (auto status = check_data_write(block); !status)
    {
        return status;
    }
    const auto status =
        io_status(device_->write_blocks(static_cast<u64>(block) * (block_size_ / 512), {data.data(), block_size_}));
    if (status.ok())
    {
        ++write_sequence_;
    }
    return status;
}

Status Ext4FileSystem::write_block(u32 block, const Block& data)
{
    if (durable())
    {
        if (failed_)
        {
            return Status::io_error("ext4 I/O failed; further writes disabled");
        }
        if (!writable_)
        {
            return Status::denied("ext4 mounted read-only");
        }
        if (!device_ || block >= blocks_)
        {
            return io_status(corrupt());
        }
        auto slot = transaction_slot(block);
        if (slot >= transaction_count_)
        {
            if (transaction_count_ == transaction_capacity)
            {
                return Status::overflow("ext4 durable transaction capacity exceeded");
            }
            // A staged block bypasses the clean cache until this batch ends.
            MetadataCache::forget(nodes_[0].cache_, block);
            slot = transaction_count_++;
            transaction_blocks_[slot] = block;
        }
        else if (auto status = undo_save(slot); !status)
        {
            return status;
        }
        sealed_inode_[slot] = 0;
        auto& staged = transaction_data_[slot];
        bulk::move(staged.data(), data.data(), block_size_);
        // The superblock and descriptor checksums cover their final bytes.
        if (metadata_csum_ && block == 1024 / block_size_)
        {
            auto* super = staged.data() + 1024 % block_size_;
            ext4_detail::put_le32(
                super + ext4_detail::superblock_checksum_offset,
                ext4_detail::superblock_checksum(super)
            );
        }
        if ((metadata_csum_ || gdt_csum_) && block > first_data_ && block - first_data_ - 1 < desc_blocks_)
        {
            const u32 per = block_size_ / desc_size_, first = (block - first_data_ - 1) * per;
            for (u32 group = first; group < groups_ && group < first + per; ++group)
            {
                auto* d = staged.data() + descriptor_offset(group);
                ext4_detail::put_le16(d + 30, group_checksum(group, d));
            }
        }
        return Status::success();
    }
    MetadataCache::forget(nodes_[0].cache_, block);
    if (failed_)
    {
        return Status::io_error("ext4 I/O failed; further writes disabled");
    }
    if (!writable_)
    {
        return Status::denied("ext4 mounted read-only");
    }
    if (!device_ || block >= blocks_)
    {
        return io_status(corrupt());
    }
    if (!dirty_)
    {
        std::array<std::byte, 1024> super{};
        if (auto status = io_status(device_->read_blocks(2, super)); !status.ok())
        {
            return status;
        }
        w16(super.data() + 58, 0);
        if (auto status = io_status(device_->write_blocks(2, super)); !status.ok())
        {
            return status;
        }
        if (auto status = io_status(device_->flush()); !status.ok())
        {
            return status;
        }
        dirty_ = true;
    }
    const u64 sector = static_cast<u64>(block) * (block_size_ / 512);
    if (block == 1024 / block_size_)
    {
        auto updated = data;
        w16(updated.data() + 1024 % block_size_ + 58, 0);
        const auto status = io_status(device_->write_blocks(sector, {updated.data(), block_size_}));
        if (status.ok())
        {
            ++write_sequence_;
        }
        return status;
    }
    const auto status = io_status(device_->write_blocks(sector, {data.data(), block_size_}));
    if (status.ok())
    {
        ++write_sequence_;
    }
    return status;
}

Result<Ext4FileSystem::Inode> Ext4FileSystem::inode(u32 ino, FileAttributes* times) const
{
    if (failed_)
    {
        return Status::io_error("ext4 is quarantined");
    }
    if (!ino || ino > inodes_)
    {
        return io_status(corrupt());
    }
    const auto group = (ino - 1) / inodes_per_group_;
    Block buffer;
    Inode out{};
    const auto table = group_layout_[group].table;
    const auto offset = ((ino - 1) % inodes_per_group_) * inode_size_;
    const auto block = table + offset / block_size_;
    const auto within = offset % block_size_;
    if (const auto slot = transaction_slot(block); slot < transaction_count_)
    {
        const auto* source = transaction_data_[slot].data() + within;
        if (metadata_csum_ && sealed_inode_[slot] != ino
            && !ext4_detail::inode_checksum_valid(csum_seed_, ino, source, inode_size_))
        {
            return Status::io_error("ext4 inode checksum mismatch");
        }
        OK_PATH_COUNT(staged_inodes);
        bulk::copy(out.data(), source, inode_size_);
    }
    else
    {
        MetadataCache cache(nodes_[0].cache_, cache_memory_, cache_account_);
        if (auto status = cache.read(
                {block, MetadataCache::Kind::table},
                1u << (within / inode_size_),
                {buffer.data(), block_size_},
                failed_ || report_.frozen || checkpoint_.phase != Phase::idle,
                [&] { return read_block(block, buffer); },
                [&]() -> Status
                {
                    if (metadata_csum_
                        && !ext4_detail::inode_checksum_valid(csum_seed_, ino, buffer.data() + within, inode_size_))
                    {
                        return Status::io_error("ext4 inode checksum mismatch");
                    }
                    return {};
                },
                within,
                {out.data(), inode_size_}
            );
            !status)
        {
            return status;
        }
    }
    if (r32(out.data() + 108))
    {
        return Status::unsupported("ext4 files above 4 GiB are unsupported");
    }
    if (maintained())
    {
        if (auto status = validate_times(out, times); !status)
        {
            return status;
        }
    }
    return out;
}

Status Ext4FileSystem::save_inode(u32 ino, const Inode& data, bool accepting_page)
{
    OK_PATH_COUNT(inode_stores);
    if (io_ino_ == ino)
    {
        io_ino_ = 0;
    }
    if (!ino || ino > inodes_)
    {
        return io_status(corrupt());
    }
    const auto table = group_layout_[(ino - 1) / inodes_per_group_].table;
    const auto offset = ((ino - 1) % inodes_per_group_) * inode_size_;
    const auto block = table + offset / block_size_;
    const auto update = [&](Block& image)
    {
        auto* record = image.data() + offset % block_size_;
        bulk::copy(record, data.data(), inode_size_);
        if (metadata_csum_ && !ext4_detail::all_zero(data.data(), inode_size_))
        {
            ext4_detail::seal_inode(csum_seed_, ino, record, inode_size_);
        }
    };
    // First staging invalidated the clean tag. No reader can refill it
    // before checkpoint or abort. Save the old image before patching.
    if (const auto slot = transaction_slot(block); slot < transaction_count_ && !failed_ && writable_)
    {
        // Page acceptance checkpoints undo immediately after this infallible patch.
        if (!accepting_page)
        {
            if (auto status = undo_save(slot); !status)
            {
                return status;
            }
        }
        update(transaction_data_[slot]);
        sealed_inode_[slot] = ino;
        return {};
    }
    Block buffer;
    if (auto status = read_block(block, buffer); !status)
    {
        return status;
    }
    update(buffer);
    auto status = write_block(block, buffer);
    if (status && durable())
    {
        sealed_inode_[transaction_count_ - 1] = ino;
    }
    return status;
}

Result<u32> Ext4FileSystem::map(
    const Inode& node,
    u32 logical,
    u32 owner,
    bool writing,
    u32* run,
    u32* reservation
) const
{
    if (!(r32(node.data() + 32) & extents_flag))
    {
        return Status::unsupported("ext4 inode is not extent-backed");
    }
    const std::byte* header = node.data() + 40;
    usize available = 60;
    Block tree; // Descent reads the entire filesystem block before inspecting it.
    int expected_depth = -1;
    for (usize level = 0; level < 5; ++level)
    {
        const auto entries = r16(header + 2), maximum = r16(header + 4), depth = r16(header + 6);
        if (r16(header) != extent_magic || entries > maximum || maximum > (available - 12) / 12 || depth > 3
            || (expected_depth >= 0 && depth != expected_depth))
        {
            return io_status(corrupt());
        }
        if (!depth)
        {
            u64 previous_end = 0;
            for (u16 i = 0; i < entries; ++i)
            {
                const auto* e = header + 12 + i * 12;
                const auto start = r32(e);
                const auto count = r16(e + 4);
                const u32 length = count > 32768 ? count - 32768 : count;
                const auto physical = r32(e + 8);
                if (!length || start < previous_end || r16(e + 6) || static_cast<u64>(start) + length > u64{1} << 32
                    || physical >= blocks_ || length > blocks_ - physical)
                {
                    return io_status(corrupt());
                }
                previous_end = static_cast<u64>(start) + length;
                if (!data_range(physical, length))
                {
                    return io_status(corrupt());
                }
                if (logical >= start && logical - start < length)
                {
                    if (count > 32768)
                    {
                        if (writing)
                        {
                            return Status::unsupported("write into an unwritten ext4 extent");
                        }
                        if (reservation)
                        {
                            *reservation = physical + logical - start;
                        }
                        return u32{0}; // Unwritten extent reads as zeros.
                    }
                    if (run)
                    {
                        *run = length - (logical - start);
                    }
                    return physical + logical - start;
                }
            }
            return u32{0};
        }
        u32 next = 0;
        for (u16 i = 0; i < entries; ++i)
        {
            const auto* e = header + 12 + i * 12;
            if (r32(e) > logical)
            {
                break;
            }
            if (r16(e + 8))
            {
                return Status::unsupported("64-bit extent index");
            }
            next = r32(e + 4);
        }
        if (!next)
        {
            return u32{0};
        }
        if (!data_block(next))
        {
            return io_status(corrupt());
        }
        expected_depth = depth - 1;
        MetadataCache cache(nodes_[0].cache_, cache_memory_, cache_account_);
        if (auto status = cache.read(
                {next, MetadataCache::Kind::extent, owner, r32(node.data() + 100)},
                1,
                {tree.data(), block_size_},
                !owner || failed_ || report_.frozen || checkpoint_.phase != Phase::idle
                    || transaction_slot(next) < transaction_count_,
                [&] { return read_block(next, tree); },
                [&]() -> Status
                {
                    const auto* h = tree.data();
                    if (owner && metadata_csum_
                        && (r16(h + 4) > (block_size_ - 12) / 12
                            || ext4_detail::extent_block_checksum(inode_seed_of(owner, node), h)
                                   != r32(h + ext4_detail::extent_tail_offset(h))))
                    {
                        return Status::io_error("ext4 extent block checksum mismatch");
                    }
                    return {};
                }
            );
            !status)
        {
            return status;
        }
        header = tree.data();
        available = block_size_;
    }
    return io_status(corrupt());
}

Result<u32> Ext4FileSystem::symlink_block(const Inode& node) const
{
    const auto* p = node.data();
    const auto size = file_size(p), flags = r32(p + 32);
    // The durable profile admits an extended-attribute block, which i_blocks
    // also counts.
    const u32 attribute = durable() ? r32(p + 104) : 0;
    const auto sectors = r32(p + 28) - (attribute ? block_size_ / 512 : 0u);
    if ((r16(p) & mode_type_mask) != mode_symlink)
    {
        return Status::invalid_argument("not a symbolic link");
    }
    // Inline pathname bytes are never interpreted as block pointers. The
    // supported subset has no encryption or inline-data inodes.
    if ((flags != 0 && flags != extents_flag) || (r32(p + 104) && !attribute) || r16(p + 116) || r16(p + 118)
        || (attribute && r32(p + 28) < block_size_ / 512))
    {
        return Status::unsupported("unsupported ext4 symbolic link layout");
    }
    if (!size || size >= block_size_)
    {
        return io_status(corrupt());
    }
    if (!sectors)
    {
        if (flags || size >= fast_symlink_capacity)
        {
            return io_status(corrupt());
        }
        return u32{0};
    }
    if (sectors != block_size_ / 512)
    {
        return io_status(corrupt());
    }
    u32 physical;
    if (flags == extents_flag)
    {
        // Linux stores a block symlink in one initialized logical block.
        if (r16(p + 40) != extent_magic || r16(p + 42) != 1 || r16(p + 44) != 4 || r16(p + 46) || r32(p + 52)
            || r16(p + 56) != 1 || r16(p + 58))
        {
            return io_status(corrupt());
        }
        physical = r32(p + 60);
    }
    else
    {
        // Accept the canonical legacy one-direct-block symlink, without
        // introducing indirect block support for ordinary files.
        physical = r32(p + 40);
        for (usize offset = 44; offset < 100; offset += 4)
        {
            if (r32(p + offset))
            {
                return io_status(corrupt());
            }
        }
    }
    if (!data_block(physical))
    {
        return io_status(corrupt());
    }
    return physical;
}

Result<usize> Ext4FileSystem::read_symlink(const Inode& node, usize offset, std::span<std::byte> out) const
{
    auto physical = symlink_block(node);
    if (!physical)
    {
        return physical.status();
    }
    PathString scratch;
    const std::byte* target = node.data() + 40;
    if (physical.value())
    {
        auto block = scratch.scratch_page();
        if (!block)
        {
            return block.status();
        }
        if (auto status = read_block(physical.value(), *block.value()); !status.ok())
        {
            return status;
        }
        target = block.value()->data();
    }
    const auto size = file_size(node.data());
    if (target[size] != std::byte{0})
    {
        return io_status(corrupt());
    }
    for (usize i = 0; i < size; ++i)
    {
        if (target[i] == std::byte{0})
        {
            return io_status(corrupt());
        }
    }
    const usize count = offset >= size ? 0 : (out.size() < size - offset ? out.size() : size - offset);
    for (usize i = 0; i < count; ++i)
    {
        out[i] = target[offset + i];
    }
    return count;
}

bool Ext4FileSystem::blockless_inode(const Inode& node)
{
    const auto* p = node.data();
    const auto type = r16(p) & mode_type_mask;
    if ((type != mode_socket && type != mode_fifo) || r32(p + 4) || r32(p + 28) || r32(p + 32) || r32(p + 108))
    {
        return false;
    }
    for (usize offset = 40; offset < 100; ++offset)
    {
        if (p[offset] != std::byte{})
        {
            return false;
        }
    }
    return true;
}

Status Ext4FileSystem::writable(const Inode& node, bool recovering) const
{
    if (failed_)
    {
        return Status::io_error("ext4 I/O or metadata failure; further writes disabled");
    }
    if (!writable_)
    {
        return Status::denied("ext4 mounted read-only");
    }
    if ((r16(node.data()) & mode_type_mask) == mode_symlink)
    {
        return symlink_block(node).status();
    }
    if (const auto type = r16(node.data()) & mode_type_mask; type == mode_socket || type == mode_fifo)
    {
        return blockless_inode(node) ? Status::success()
                                     : Status::unsupported("ext4 special inode owns blocks or flags");
    }
    if (durable())
    {
        // Recovery completes an earlier mutation. Ignore policy, never unknown layouts.
        constexpr u32 sync = 0x8, immutable = 0x10, append = 0x20, nodump = 0x40, noatime = 0x80;
        constexpr u32 journal_data = 0x4000, notail = 0x8000, project_inherit = 0x20000000;
        constexpr u32 policy = sync | immutable | append | nodump | noatime | journal_data | notail | project_inherit;
        const auto flags = r32(node.data() + 32) & ~(recovering ? policy : 0u);
        // An inline inode: metadata may change; its data converts first
        // (inline_expand) and never reaches the extent code.
        if (is_inline(node))
        {
            if (flags & ~inline_flag & ~noatime)
            {
                return Status::unsupported("ext4 durable write requires a plain inline inode");
            }
            return Status::success();
        }
        // Any extent tree depth; the traversal validates each block it visits.
        const bool directory = (r16(node.data()) & mode_type_mask) == mode_directory;
        if (!(flags & extents_flag) || (flags & ~(extents_flag | (directory ? index_flag : 0u)))
            || r16(node.data() + 40) != extent_magic || r16(node.data() + 44) != 4 || r16(node.data() + 42) > 4
            || r16(node.data() + 46) > 3 || (r16(node.data() + 46) && !r16(node.data() + 42)) || r16(node.data() + 116)
            || r16(node.data() + 118))
        {
            return Status::unsupported("ext4 durable write requires a plain extent inode");
        }
        // An extended-attribute block is preserved (and released with the inode).
        if (const u32 attribute = r32(node.data() + 104); attribute && !data_block(attribute))
        {
            return io_status(corrupt());
        }
        return Status::success();
    }
    if (r32(node.data() + 32) != extents_flag || r16(node.data() + 40) != extent_magic || r16(node.data() + 46) != 0
        || r16(node.data() + 42) > 4 || r16(node.data() + 44) != 4 || r32(node.data() + 104) || r16(node.data() + 116))
    {
        return Status::unsupported("ext4 write requires inline plain extents");
    }
    for (u16 i = 0; i < r16(node.data() + 42); ++i)
    {
        if (r16(node.data() + 56 + i * 12) > 32768 || r16(node.data() + 58 + i * 12))
        {
            return Status::unsupported("unwritten/64-bit extent mutation unsupported");
        }
    }
    const auto logical_limit = (static_cast<u64>(file_size(node.data())) + block_size_ - 1) / block_size_;
    u64 previous_end = 0, allocated = 0;
    for (u16 i = 0; i < r16(node.data() + 42); ++i)
    {
        const auto* extent = node.data() + 52 + i * 12;
        const auto logical = r32(extent), physical = r32(extent + 8);
        const auto length = r16(extent + 4);
        if (!length || logical < previous_end || physical >= blocks_ || length > blocks_ - physical)
        {
            return io_status(corrupt());
        }
        previous_end = static_cast<u64>(logical) + length;
        if (previous_end > logical_limit)
        {
            return Status::unsupported("initialized extents beyond EOF are not writable");
        }
        if (!data_range(physical, length))
        {
            return io_status(corrupt());
        }
        for (u16 j = 0; j < i; ++j)
        {
            const auto* other = node.data() + 52 + j * 12;
            const auto begin = r32(other + 8);
            if (physical < static_cast<u64>(begin) + r16(other + 4) && begin < static_cast<u64>(physical) + length)
            {
                return io_status(corrupt());
            }
        }
        allocated += length;
    }
    if (allocated * (block_size_ / 512) != r32(node.data() + 28))
    {
        return io_status(corrupt());
    }
    return Status::success();
}

Status Ext4FileSystem::append(Inode& node, u32 logical, u32 physical)
{
    if (auto status = writable(node); !status.ok())
    {
        return status;
    }
    auto* h = node.data() + 40;
    auto count = r16(h + 2);
    u16 position = 0;
    while (position < count && r32(h + 12 + position * 12) < logical)
    {
        ++position;
    }
    if (position < count && r32(h + 12 + position * 12) == logical)
    {
        return io_status(corrupt());
    }
    if (position > 0)
    {
        auto* previous = h + 12 + (position - 1) * 12;
        const auto length = r16(previous + 4);
        if (logical < r32(previous) + length)
        {
            return io_status(corrupt());
        }
        if (logical == r32(previous) + length && physical == r32(previous + 8) + length && length < 32768)
        {
            w16(previous + 4, length + 1);
            w32(node.data() + 28, r32(node.data() + 28) + block_size_ / 512);
            return Status::success();
        }
    }
    if (position < count)
    {
        auto* next = h + 12 + position * 12;
        const auto length = r16(next + 4);
        if (logical + 1 == r32(next) && physical + 1 == r32(next + 8) && length < 32768)
        {
            w32(next, logical);
            w32(next + 8, physical);
            w16(next + 4, length + 1);
            w32(node.data() + 28, r32(node.data() + 28) + block_size_ / 512);
            return Status::success();
        }
    }
    if (count >= 4)
    {
        return Status::overflow("ext4 inline extent capacity exceeded");
    }
    for (u16 i = count; i > position; --i)
    {
        for (usize j = 0; j < 12; ++j)
        {
            h[12 + i * 12 + j] = h[12 + (i - 1) * 12 + j];
        }
    }
    auto* entry = h + 12 + position * 12;
    w32(entry, logical);
    w16(entry + 4, 1);
    w16(entry + 6, 0);
    w32(entry + 8, physical);
    w16(h + 2, count + 1);
    w32(node.data() + 28, r32(node.data() + 28) + block_size_ / 512);
    return Status::success();
}

Status Ext4FileSystem::counts(u32 group, bool is_inode, int delta, bool directory)
{
    if (group >= groups_ || (delta != -1 && delta != 1))
    {
        return io_status(corrupt());
    }
    Block buffer{};
    if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
    {
        return status;
    }
    auto* d = buffer.data() + descriptor_offset(group);
    const usize field = is_inode ? 14 : 12;
    const auto value = static_cast<int>(r16(d + field)) + delta;
    const auto limit = is_inode ? inodes_per_group_ : group_layout_[group].end - group_layout_[group].begin;
    if (value < 0 || static_cast<u32>(value) > limit)
    {
        return io_status(corrupt());
    }
    w16(d + field, static_cast<u16>(value));
    if (is_inode && directory)
    {
        const auto directories = static_cast<int>(r16(d + 16)) - delta;
        if (directories < 0 || static_cast<u32>(directories) > inodes_per_group_)
        {
            return io_status(corrupt());
        }
        w16(d + 16, static_cast<u16>(directories));
    }
    Block super{};
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    const usize superfield = is_inode ? 16 : 12;
    const auto old = r32(s + superfield);
    if ((delta < 0 && !old) || (delta > 0 && old == ~u32{0}))
    {
        return io_status(corrupt());
    }
    w32(s + superfield, delta < 0 ? old - 1 : old + 1);
    if (auto status = write_block(descriptor_block(group), buffer); !status.ok())
    {
        return status;
    }
    return write_block(1024 / block_size_, super);
}

Result<u32> Ext4FileSystem::allocate(bool is_inode, bool directory)
{
    if (durable())
    {
        if (!is_inode && blocks_counted_ && !blocks_left_)
        {
            return Status::no_space("ext4 allocation exhausted");
        }
        // The hint may be stale after undo. Visit the skipped prefix last.
        u32 hint = !is_inode && next_block_ >= first_data_ && next_block_ < blocks_ ? next_block_ - first_data_ : 0;
        if (!is_inode && blocks_counted_)
        {
            // Undo returned these groups in reverse allocation order.
            hint = block_groups_[(blocks_left_ - 1) % block_groups_.size()] * blocks_per_group_;
        }
        const u32 first_group = hint / blocks_per_group_, first_bit = hint % blocks_per_group_;
        for (u32 scan = 0; scan < groups_ + (first_bit != 0); ++scan)
        {
            const u32 group = (first_group + scan) % groups_;
            Block buffer{};
            if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
            {
                return status;
            }
            const auto* d = buffer.data() + descriptor_offset(group);
            if (!r16(d + (is_inode ? 14 : 12)))
            {
                continue;
            }
            const u16 flags = r16(d + 18);
            // An inode table that was never zeroed cannot hold a new inode.
            if (is_inode && (flags & 1u) && !(flags & 4u))
            {
                continue;
            }
            const bool uninitialized = flags & (is_inode ? 1u : 2u);
            if (uninitialized)
            {
                if (auto status = initialize_group(group, is_inode); !status)
                {
                    return status;
                }
            }
            const auto bitmap = is_inode ? group_layout_[group].inode_bitmap : group_layout_[group].block_bitmap;
            // A synthesized bitmap has no checksum in the old descriptor.
            const ext4_detail::BitmapChecksum checksum(d, is_inode, desc_size_, metadata_csum_ && !uninitialized);
            // This mount sealed a staged bitmap itself; only bytes from the disk are checked.
            const bool staged = transaction_slot(bitmap) < transaction_count_;
            MetadataCache cache(nodes_[0].cache_, cache_memory_, cache_account_);
            if (auto status = cache.read(
                    {bitmap,
                     is_inode ? MetadataCache::Kind::inode_bitmap : MetadataCache::Kind::block_bitmap,
                     group,
                     checksum.expected},
                    1,
                    {buffer.data(), block_size_},
                    failed_ || report_.frozen || checkpoint_.phase != Phase::idle || staged,
                    [&] { return read_block(bitmap, buffer); },
                    [&]() -> Status
                    {
                        if (staged)
                        {
                            return {};
                        }
                        return checksum
                            .verify(csum_seed_, buffer.data(), (is_inode ? inodes_per_group_ : blocks_per_group_) / 8);
                    }
                );
                !status)
            {
                return status;
            }
            const auto per = is_inode ? inodes_per_group_ : blocks_per_group_;
            const auto base = is_inode ? group * per + 1 : first_data_ + group * per;
            const auto total = is_inode ? inodes_ + 1 : blocks_;
            const u32 limit = scan == groups_ ? first_bit : per;
            for (u32 bit = scan ? 0 : first_bit; bit < limit && base + bit < total; ++bit)
            {
                if (is_inode && base + bit < first_inode_)
                {
                    continue;
                }
                const auto byte = std::to_integer<u8>(buffer[bit / 8]);
                if (byte == 0xff)
                {
                    bit |= 7u;
                    continue;
                }
                const u8 mask = static_cast<u8>(1u << (bit % 8));
                if (byte & mask)
                {
                    continue;
                }
                if (!is_inode)
                {
                    if (reserved_data(base + bit))
                    {
                        continue;
                    }
                    if (!data_block(base + bit))
                    {
                        return io_status(corrupt());
                    }
                    // A block freed by this transaction keeps its old owner
                    // on disk until the commit; ordered data must not reuse it.
                    auto free = committed_free(group, bit);
                    if (!free)
                    {
                        return free.status();
                    }
                    if (!free.value())
                    {
                        continue;
                    }
                }
                buffer[bit / 8] = std::byte(byte | mask);
                if (auto status = write_block(bitmap, buffer); !status.ok())
                {
                    return status;
                }
                if (auto status = update_group(group, is_inode, &buffer, -1, directory, bit); !status.ok())
                {
                    return status;
                }
                if (!is_inode)
                {
                    delayed_.capacity = delayed_.count;
                    batch_allocated_ = true;
                    next_block_ = base + bit + 1;
                    const u32 slot = blocks_counted_ ? --blocks_left_ : undo_allocated_;
                    block_groups_[slot % block_groups_.size()] = static_cast<u16>(group);
                    ++undo_allocated_;
                }
                return base + bit;
            }
        }
        if (!is_inode)
        {
            blocks_counted_ = true;
            blocks_left_ = 0;
        }
        return Status::no_space("ext4 allocation exhausted");
    }
    for (u32 group = 0; group < groups_; ++group)
    {
        Block buffer{};
        if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
        {
            return status;
        }
        const auto* d = buffer.data() + descriptor_offset(group);
        if (!r16(d + (is_inode ? 14 : 12)))
        {
            continue;
        }
        const auto bitmap = r32(d + (is_inode ? 4 : 0));
        if (auto status = read_block(bitmap, buffer); !status.ok())
        {
            return status;
        }
        const auto per = is_inode ? inodes_per_group_ : blocks_per_group_;
        const auto base = is_inode ? group * per + 1 : first_data_ + group * per;
        const auto total = is_inode ? inodes_ + 1 : blocks_;
        for (u32 bit = 0; bit < per && base + bit < total; ++bit)
        {
            if (is_inode && base + bit < first_inode_)
            {
                continue;
            }
            auto byte = std::to_integer<u8>(buffer[bit / 8]);
            const u8 mask = static_cast<u8>(1u << (bit % 8));
            if (byte & mask)
            {
                continue;
            }
            if (!is_inode && !data_block(base + bit))
            {
                return io_status(corrupt());
            }
            buffer[bit / 8] = std::byte(byte | mask);
            if (auto status = write_block(bitmap, buffer); !status.ok())
            {
                return status;
            }
            if (auto status = counts(group, is_inode, -1, directory); !status.ok())
            {
                return status;
            }
            return base + bit;
        }
    }
    return Status::no_space("ext4 allocation exhausted");
}

Status Ext4FileSystem::free_number(u32 number, bool is_inode, bool directory)
{
    if (number < (is_inode ? first_inode_ : first_data_) || number >= (is_inode ? inodes_ + 1 : blocks_))
    {
        return io_status(corrupt());
    }
    if (!is_inode && !data_block(number))
    {
        return io_status(corrupt());
    }
    const auto per = is_inode ? inodes_per_group_ : blocks_per_group_;
    const auto index = number - (is_inode ? 1 : first_data_);
    const auto group = index / per, bit = index % per;
    if (durable())
    {
        Block buffer{};
        if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
        {
            return status;
        }
        if (r16(buffer.data() + descriptor_offset(group) + 18) & (is_inode ? 1u : 2u))
        {
            return io_status(corrupt());
        }
        const auto bitmap = is_inode ? group_layout_[group].inode_bitmap : group_layout_[group].block_bitmap;
        const ext4_detail::BitmapChecksum
            checksum(buffer.data() + descriptor_offset(group), is_inode, desc_size_, metadata_csum_);
        // This mount sealed a staged bitmap itself; only bytes from the disk are checked.
        const bool staged = transaction_slot(bitmap) < transaction_count_;
        MetadataCache cache(nodes_[0].cache_, cache_memory_, cache_account_);
        if (auto status = cache.read(
                {bitmap,
                 is_inode ? MetadataCache::Kind::inode_bitmap : MetadataCache::Kind::block_bitmap,
                 group,
                 checksum.expected},
                1,
                {buffer.data(), block_size_},
                failed_ || report_.frozen || checkpoint_.phase != Phase::idle || staged,
                [&] { return read_block(bitmap, buffer); },
                [&]() -> Status
                {
                    if (staged)
                    {
                        return {};
                    }
                    return checksum
                        .verify(csum_seed_, buffer.data(), (is_inode ? inodes_per_group_ : blocks_per_group_) / 8);
                }
            );
            !status)
        {
            return status;
        }
        const auto byte = std::to_integer<u8>(buffer[bit / 8]);
        const auto mask = static_cast<u8>(1u << (bit % 8));
        if (!(byte & mask))
        {
            return io_status(corrupt());
        }
        buffer[bit / 8] = std::byte(byte & ~mask);
        if (auto status = write_block(bitmap, buffer); !status.ok())
        {
            return status;
        }
        if (!is_inode)
        {
            if (auto status = transaction_forget(number); !status)
            {
                return status;
            }
            // A block allocated in this batch can be reused immediately.
            blocks_counted_ = false;
            ++batch_freed_;
        }
        return update_group(group, is_inode, &buffer, 1, directory, bit);
    }
    Block buffer{};
    if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
    {
        return status;
    }
    const auto bitmap = r32(buffer.data() + descriptor_offset(group) + (is_inode ? 4 : 0));
    if (auto status = read_block(bitmap, buffer); !status.ok())
    {
        return status;
    }
    const auto byte = std::to_integer<u8>(buffer[bit / 8]);
    const auto mask = static_cast<u8>(1u << (bit % 8));
    if (!(byte & mask))
    {
        return io_status(corrupt());
    }
    buffer[bit / 8] = std::byte(byte & ~mask);
    if (auto status = write_block(bitmap, buffer); !status.ok())
    {
        return status;
    }
    return counts(group, is_inode, 1, directory);
}

Result<Ext4FileSystem::DirectoryBlock> Ext4FileSystem::directory_block(
    u32 ino,
    const Inode& directory,
    u32 logical,
    Block& out
) const
{
    OK_PATH_COUNT(directory_blocks);
    if (is_inline(directory))
    {
        if (logical)
        {
            return io_status(corrupt());
        }
        return inline_directory_block(ino, directory, out);
    }
    auto physical = map(directory, logical, ino);
    if (!physical)
    {
        return physical.status();
    }
    if (!physical.value())
    {
        return io_status(corrupt());
    }
    MetadataCache cache(nodes_[0].cache_, cache_memory_, cache_account_);
    if (auto status = cache.read(
            {physical.value(),
             MetadataCache::Kind::directory,
             ino,
             r32(directory.data() + 100),
             (r32(directory.data() + 32) & index_flag) | (logical == 0)},
            1,
            {out.data(), block_size_},
            failed_ || report_.frozen || checkpoint_.phase != Phase::idle
                || transaction_slot(physical.value()) < transaction_count_,
            [&] { return read_block(physical.value(), out); },
            [&]() -> Status
            {
                if (durable())
                {
                    if (auto status = verify_directory_block(ino, directory, logical, out); !status)
                    {
                        return status;
                    }
                }
                const bool indexed = r32(directory.data() + 32) & index_flag;
                if (indexed && logical && ext4_detail::spanning_empty(out.data(), block_size_))
                {
                    return {};
                }
                const auto end = indexed && !logical ? block_size_ : directory_end();
                return ext4_detail::valid_directory_records(out.data(), end, ino, inodes_, !logical)
                           ? Status{} : io_status(corrupt());
            }
        );
        !status)
    {
        return status;
    }
    DirectoryBlock info{physical.value(), block_size_, false, false};
    if (!durable())
    {
        return info;
    }
    if (r32(directory.data() + 32) & index_flag)
    {
        if (!logical)
        {
            info.root = true;
        }
        else if (ext4_detail::spanning_empty(out.data(), block_size_))
        {
            info.skip = true;
        }
    }
    if (!info.root && !info.skip)
    {
        info.end = directory_end();
    }
    return info;
}

Result<Ext4FileSystem::Location> Ext4FileSystem::find(
    u32 dir,
    const Inode& directory,
    std::string_view name,
    DirectoryEdit* edit
) const
{
    OK_PATH_COUNT(directory_searches);
    if ((r16(directory.data()) & mode_type_mask) != mode_directory)
    {
        return Status::invalid_argument("not a directory");
    }
    const auto size = directory_size(directory);
    if (!size || size % block_size_ || ((r32(directory.data() + 32) & index_flag) && !dir_index_))
    {
        return io_status(corrupt());
    }
    const bool indexed = durable() && (r32(directory.data() + 32) & index_flag);
    const auto search = [&](u32 logical, bool leaf = false) -> Result<Location>
    {
        // Keep the first gap while checking the rest for duplicates.
        Block scratch;
        auto& data = edit && !edit->physical ? edit->data : scratch;
        u16 previous = static_cast<u16>(block_size_);
        auto info = directory_block(dir, directory, logical, data);
        if (!info)
        {
            return info.status();
        }
        if (info.value().skip)
        {
            if (leaf && metadata_csum_)
            {
                return io_status(corrupt()); // The index selected an internal node as a leaf.
            }
            return Status::not_found("ext4 directory entry not found");
        }
        Result<Location> found = Status::not_found("ext4 directory entry not found");
        if (!ext4_detail::walk_dirents(
                data.data(),
                info.value().end,
                [&](const ext4_detail::Dirent& entry)
                {
                    if (entry.inode && entry.name == name)
                    {
                        if (edit)
                        {
                            if (&data != &edit->data)
                            {
                                bulk::copy(edit->data.data(), data.data(), block_size_);
                            }
                            edit->physical = info.value().physical;
                            edit->offset = static_cast<u16>(entry.offset);
                            edit->length = entry.length;
                            edit->previous = previous;
                        }
                        found = Location{
                            info.value().physical,
                            static_cast<u16>(entry.offset),
                            entry.length,
                            entry.inode,
                            previous
                        };
                        return false;
                    }
                    if (edit && !edit->physical && !indexed
                        && entry.length - entry.used() >= aligned_entry(name.size()))
                    {
                        edit->physical = info.value().physical;
                        edit->offset = static_cast<u16>(entry.offset);
                        edit->length = entry.length;
                        edit->used = entry.used();
                    }
                    previous = static_cast<u16>(entry.offset);
                    return true;
                }
            ))
        {
            return io_status(corrupt());
        }
        return found;
    };
    u32 searched_leaf = 0;
    if (indexed && name != "." && name != "..")
    {
        // Several adjacent leaves can have the same continuation key.
        // Searching again by that key would jump to the last equal one.
        u32 next_hash = 0;
        auto leaf = htree_leaf(dir, directory, name, &next_hash);
        if (!leaf)
        {
            return leaf.status();
        }
        auto found = search(leaf.value(), true);
        if (found || found.status().code() != StatusCode::not_found || !next_hash)
        {
            return found;
        }
        // Only a collision miss needs the slower enumeration walk.
        searched_leaf = leaf.value();
    }
    for (u32 logical = searched_leaf ? 1 : 0; logical < size / block_size_; ++logical)
    {
        if (searched_leaf && logical == searched_leaf)
        {
            continue;
        }
        auto found = search(logical);
        if (found || found.status().code() != StatusCode::not_found)
        {
            return found;
        }
        if (indexed && !searched_leaf)
        {
            break; // '.' and '..' live in the htree root.
        }
    }
    return name == "." || name == ".." ? io_status(corrupt()) : Status::not_found("ext4 directory entry not found");
}

Result<u32> Ext4FileSystem::child(u32 dir, const Inode& directory, std::string_view name) const
{
    auto location = find(dir, directory, name);
    if (!location)
    {
        return location.status();
    }
    return location.value().inode;
}

Status Ext4FileSystem::insert(
    u32 parent,
    Inode& directory,
    std::string_view name,
    u32 ino,
    NodeType type,
    DirectoryEdit* edit
)
{
    if (auto status = inline_expand(parent, directory); !status)
    {
        return status;
    }
    if (durable())
    {
        if (r32(directory.data() + 32) & index_flag)
        {
            return htree_insert(parent, directory, name, ino, type);
        }
        const auto needed = aligned_entry(name.size());
        const auto count = file_size(directory.data()) / block_size_;
        const auto place = [&](Block& data, usize offset, u16 length, u16 used)
        {
            auto* record = data.data() + offset;
            if (used)
            {
                w16(record + 4, used);
                record += used;
            }
            w32(record, ino);
            w16(record + 4, static_cast<u16>(length - used));
            record[6] = std::byte(name.size());
            record[7] = std::byte(directory_type(type));
            for (usize i = 0; i < name.size(); ++i)
            {
                record[8 + i] = std::byte(name[i]);
            }
        };
        const auto publish = [&](u32 physical, Block& data) -> Status
        {
            if (auto status = write_directory_block(parent, directory, physical, data); !status)
            {
                return status;
            }
            if (type == NodeType::directory)
            {
                w16(directory.data() + 26, r16(directory.data() + 26) + 1);
            }
            return save_inode(parent, directory);
        };
        if (edit && edit->physical)
        {
            place(edit->data, edit->offset, edit->length, edit->used);
            return publish(edit->physical, edit->data);
        }
        for (u32 logical = 0; !edit && logical < count; ++logical)
        {
            Block data;
            auto info = directory_block(parent, directory, logical, data);
            if (!info)
            {
                return info.status();
            }
            bool placed = false;
            if (!ext4_detail::walk_dirents(
                    data.data(),
                    info.value().end,
                    [&](const ext4_detail::Dirent& entry)
                    {
                        if (entry.length - entry.used() < needed)
                        {
                            return true;
                        }
                        place(data, entry.offset, entry.length, entry.used());
                        placed = true;
                        return false;
                    }
                ))
            {
                return io_status(corrupt());
            }
            if (placed)
            {
                return publish(info.value().physical, data);
            }
        }
        // A full single-block directory becomes an htree, as on Linux.
        if (dir_index_ && count == 1)
        {
            return htree_create(parent, directory, name, ino, type);
        }
        if (count >= 0xffffffffu / block_size_ - 1)
        {
            return Status::no_space("ext4 directory size capacity exceeded");
        }
        auto allocation = allocate(false);
        if (!allocation)
        {
            return allocation.status();
        }
        if (auto status = extent_insert(parent, directory, count, allocation.value()); !status)
        {
            return status;
        }
        w32(directory.data() + 4, (count + 1) * block_size_);
        Block data{};
        w16(data.data() + 4, static_cast<u16>(directory_end()));
        place(data, 0, static_cast<u16>(directory_end()), 0);
        return publish(allocation.value(), data);
    }
    const auto needed = aligned_entry(name.size());
    const auto count = file_size(directory.data()) / block_size_;
    for (u32 logical = 0; logical <= count; ++logical)
    {
        Block data{};
        u32 physical = 0;
        if (logical == count)
        {
            auto allocation = allocate(false);
            if (!allocation)
            {
                return allocation.status();
            }
            physical = allocation.value();
            if (auto status = append(directory, logical, physical); !status.ok())
            {
                if (!failed_)
                {
                    static_cast<void>(free_number(physical, false));
                }
                return status;
            }
            w16(data.data() + 4, static_cast<u16>(block_size_));
            w32(directory.data() + 4, (logical + 1) * block_size_);
        }
        else
        {
            auto block = map(directory, logical);
            if (!block || !block.value())
            {
                return io_status(corrupt());
            }
            physical = block.value();
            if (auto status = read_block(physical, data); !status.ok())
            {
                return status;
            }
        }
        for (u32 offset = 0; offset < block_size_;)
        {
            if (block_size_ - offset < 8)
            {
                return io_status(corrupt());
            }
            auto* entry = data.data() + offset;
            const auto length = r16(entry + 4);
            const auto namelen = std::to_integer<u8>(entry[6]);
            if (length < 8 || length % 4 || length > block_size_ - offset || namelen > length - 8)
            {
                return io_status(corrupt());
            }
            const auto used = r32(entry) ? aligned_entry(namelen) : 0;
            if (length - used >= needed)
            {
                if (used)
                {
                    w16(entry + 4, used);
                    entry += used;
                }
                w32(entry, ino);
                w16(entry + 4, length - used);
                entry[6] = std::byte(name.size());
                entry[7] = std::byte(directory_type(type));
                for (usize i = 0; i < name.size(); ++i)
                {
                    entry[8 + i] = std::byte(name[i]);
                }
                if (auto status = write_block(physical, data); !status.ok())
                {
                    return status;
                }
                if (type == NodeType::directory)
                {
                    w16(directory.data() + 26, r16(directory.data() + 26) + 1);
                }
                return save_inode(parent, directory);
            }
            offset += length;
        }
    }
    return Status::no_space("ext4 directory full");
}

Status Ext4FileSystem::zero_tail(const Inode& node)
{
    const auto size = file_size(node.data());
    if (!(size % block_size_))
    {
        return Status::success();
    }
    // Commit earlier writes before reading and clearing the gap in place.
    if (durable() && transaction_count_)
    {
        if (auto status = data_flush(); !status)
        {
            return status;
        }
        undo_begin();
    }
    auto block = map(node, size / block_size_);
    if (!block)
    {
        return block.status();
    }
    if (!block.value())
    {
        return Status::success();
    }
    Block data{};
    if (auto status = read_block(block.value(), data); !status.ok())
    {
        return status;
    }
    bulk::fill(data.data() + size % block_size_, 0, block_size_ - size % block_size_);
    return write_data_block(block.value(), data);
}

// Storage-only helper: public truncate stages its event; orphan reclamation
// must not acquire another clock or invent a truncation event.
Status Ext4FileSystem::resize(Ext4Node& owner, Inode& node, usize size, SyncTicket* ticket)
{
    const u32 ino = owner.ino_;
    if (auto status = writable(node); !status.ok())
    {
        return status;
    }
    if (size > 0xffffffffu)
    {
        return Status::overflow("ext4 file too large");
    }
    const auto old = file_size(node.data());
    const auto growth = is_inline(node) ? 4 + credits::hint : 1;
    if (auto status = journal_reserve(size < old ? credits::truncate : growth, size && is_inline(node) ? 1 : 0);
        !status)
    {
        return status;
    }
    if (auto status = inline_expand(ino, node, !size); !status)
    {
        return status;
    }
    if (size > old)
    {
        if (write_back())
        {
            if (auto status = cache_zero_tail(owner, ino, node); !status.ok())
            {
                return status;
            }
        }
        else if (auto status = zero_tail(node); !status.ok())
        {
            return status;
        }
    }
    if (size < old && write_back())
    {
        if (auto status = cache_truncate(owner, ino, node, size); !status.ok())
        {
            return status;
        }
    }
    if (size < old && !durable())
    {
        const auto keep = static_cast<u32>((static_cast<u64>(size) + block_size_ - 1) / block_size_);
        auto* header = node.data() + 40;
        auto count = r16(header + 2);
        for (u16 i = count; i > 0; --i)
        {
            auto* e = header + 12 + (i - 1) * 12;
            const auto start = r32(e), physical = r32(e + 8);
            const auto length = r16(e + 4);
            const u32 retain = keep > start ? (keep - start < length ? keep - start : length) : 0;
            for (u32 j = retain; j < length; ++j)
            {
                if (auto status = free_number(physical + j, false); !status.ok())
                {
                    return status;
                }
            }
            w32(node.data() + 28, r32(node.data() + 28) - (length - retain) * (block_size_ / 512));
            if (!retain)
            {
                --count;
                for (usize j = 0; j < 12; ++j)
                {
                    e[j] = std::byte{0};
                }
            }
            else
            {
                w16(e + 4, static_cast<u16>(retain));
            }
        }
        w16(header + 2, count);
    }
    bool staged_tail = false;
    if (size < old && size % block_size_)
    {
        auto block = map(node, static_cast<u32>(size / block_size_), ino);
        if (!block)
        {
            return block.status();
        }
        if (block.value())
        {
            if (transaction_slot(block.value()) < transaction_count_)
            {
                return io_status(corrupt());
            }
            Block data{};
            if (auto status = read_block(block.value(), data); !status.ok())
            {
                return status;
            }
            bulk::fill(data.data() + size % block_size_, 0, block_size_ - size % block_size_);
            // Journal the tail with the shrink so the old size never exposes zeros.
            if (auto status = write_block(block.value(), data); !status.ok())
            {
                return status;
            }
            staged_tail = durable();
        }
    }
    w32(node.data() + 4, static_cast<u32>(size));
    if (size < old && durable())
    {
        const auto keep = static_cast<u32>((static_cast<u64>(size) + block_size_ - 1) / block_size_);
        if (auto status = extent_truncate(ino, node, keep, ticket != nullptr); !status)
        {
            return status;
        }
    }
    if (auto status = save_inode(ino, node); !status)
    {
        return status;
    }
    // Retire the staged block before a later append can overwrite it.
    return staged_tail || checkpoint_.truncate_ino ? journal_commit(ticket) : Status::success();
}

Status Ext4FileSystem::destroy(u32 ino)
{
    Ext4Node* victim{};
    {
        smp::ScopedSpinLock guard(identity_lock_);
        if (!gate_.owned_by_current_cpu() || ino < first_inode_)
        {
            return Status::busy("ext4 destruction requires admission and a nonreserved inode");
        }
        victim = find_locked(ino);
        if (!victim || victim->phase_ != Ext4Node::Phase::detached)
        {
            return Status::not_found("ext4 detached identity is absent");
        }
        if (victim->references_)
        {
            return Status::busy("ext4 detached inode remains held");
        }
        victim->dequeue();
        victim->phase_ = Ext4Node::Phase::retiring;
        --ready_detached_;
        --detached_;
    }
    auto data = inode(ino);
    if (!data)
    {
        return data.status();
    }
    if (r16(data.value().data() + 26))
    {
        return io_status(corrupt());
    }
    if (durable())
    {
        // Unwritten pages of a released inode are discarded, not written.
        cache_drop(*victim);
        // The orphan stays reachable until its last mappings are gone.
        if (auto status = release_inode(ino, data.value()); !status.ok())
        {
            return status;
        }
        smp::ScopedSpinLock guard(identity_lock_);
        retire_locked(*victim);
        return Status::success();
    }
    NamespaceMutation mutation(*this, maintained());
    const bool directory = (r16(data.value().data()) & mode_type_mask) == mode_directory;
    if ((r16(data.value().data()) & mode_type_mask) == mode_symlink)
    {
        if (auto status = writable(data.value()); !status.ok())
        {
            return status;
        }
        auto block = symlink_block(data.value());
        if (!block)
        {
            return block.status();
        }
        if (block.value())
        {
            if (auto status = free_number(block.value(), false); !status.ok())
            {
                return status;
            }
        }
    }
    else if (const auto type = r16(data.value().data()) & mode_type_mask; type != mode_socket && type != mode_fifo)
    {
        if (auto status = resize(*victim, data.value(), 0); !status.ok())
        {
            return status;
        }
    }
    data.value() = {}; // Clear the released inode, including ext4 orphan linkage.
    if (auto status = save_inode(ino, data.value()); !status.ok())
    {
        return status;
    }
    if (auto status = free_number(ino, true, directory); !status.ok())
    {
        return status;
    }
    {
        smp::ScopedSpinLock guard(identity_lock_);
        retire_locked(*victim);
    }
    mutation.committed = true;
    return Status::success();
}

void Ext4Node::enqueue(Ext4Node*& head)
{
    next_ = head;
    previous_ = &head;
    if (next_)
    {
        next_->previous_ = &next_;
    }
    head = this;
}

void Ext4Node::dequeue()
{
    if (previous_)
    {
        *previous_ = next_;
        if (next_)
        {
            next_->previous_ = previous_;
        }
        previous_ = nullptr;
        next_ = nullptr;
    }
}

Ext4FileSystem::NodeTable::~NodeTable()
{
    while (count)
    {
        auto* page = pages[--count];
        page->~Page();
        static_cast<void>(memory->objects().release(page, page_bytes, bytes));
    }
}

void Ext4FileSystem::add_slot(Ext4Node& slot, bool reserved)
{
    slot.fs_ = this;
    slot.reserved_ = reserved;
    slot.enqueue(vacant_[reserved]);
    auto& bucket = owners_[(reinterpret_cast<uptr>(static_cast<Node*>(&slot)) >> 4) % owners_.size()];
    slot.owner_next_ = bucket;
    bucket = &slot;
}

// The provider gate serializes growth. Publish only fully bound pages.
bool Ext4FileSystem::grow_nodes()
{
    if (!nodes_.memory || nodes_.count == nodes_.pages.size()
        || nodes_.memory->frames().page_size() != NodeTable::page_bytes)
    {
        return false;
    }
    auto& allocator = nodes_.memory->objects();
    auto storage = allocator.allocate(NodeTable::page_bytes, nodes_.bytes);
    if (!storage)
    {
        return false;
    }
    using Page = NodeTable::Page;
    auto* page = ::new (storage.value()) Page{};
    if (cache_memory_)
    {
        for (auto& slot : *page)
        {
            if (!slot.cache_.bind(*cache_memory_, cache_account_, &cache_busy_))
            {
                page->~Page();
                static_cast<void>(allocator.release(page, NodeTable::page_bytes, nodes_.bytes));
                return false;
            }
        }
    }
    smp::ScopedSpinLock guard(identity_lock_);
    nodes_.pages[nodes_.count++] = page;
    for (auto& slot : *page)
    {
        add_slot(slot, false);
    }
    return true;
}

Ext4Node* Ext4FileSystem::find_locked(u32 ino)
{
    for (auto* node = identities_[ino % identities_.size()]; node; node = node->hash_next_)
    {
        if (node->ino_ == ino)
        {
            return node;
        }
    }
    return nullptr;
}

void Ext4FileSystem::publish_locked(Ext4Node& node, u32 ino)
{
    node.dequeue();
    node.ino_ = ino;
    node.last_page_ = ~u32{0};
    node.ahead_ = 0;
    node.phase_ = Ext4Node::Phase::linked;
    auto& head = identities_[ino % identities_.size()];
    node.hash_next_ = head;
    head = &node;
}

void Ext4FileSystem::retire_locked(Ext4Node& node)
{
    auto** link = &identities_[node.ino_ % identities_.size()];
    while (*link != &node)
    {
        link = &(*link)->hash_next_;
    }
    *link = node.hash_next_;
    node.hash_next_ = nullptr;
    if (node.borrowed_identity_exposed_)
    {
        node.phase_ = Ext4Node::Phase::tombstone;
        return;
    }
    node.ino_ = 0;
    node.name_ = {};
    node.phase_ = Ext4Node::Phase::vacant;
    node.enqueue(vacant_[node.reserved_]);
}

// Only the provider holder can publish a vacant slot. Leave it on the
// free list until publication so every failed create rolls back for free.
Ext4Node* Ext4FileSystem::reserve_node(bool system)
{
    for (unsigned pool = 0; pool <= unsigned(system); ++pool)
    {
        Ext4Node* candidate;
        {
            smp::ScopedSpinLock guard(identity_lock_);
            if (vacant_[pool])
            {
                return vacant_[pool];
            }
            candidate = idle_[pool];
        }
        while (candidate)
        {
            Ext4Node* next;
            {
                smp::ScopedSpinLock guard(identity_lock_);
                next = candidate->next_;
                if (candidate->cache_dirty_)
                {
                    candidate = next;
                    continue;
                }
                candidate->phase_ = Ext4Node::Phase::retiring;
            }
            // Slab and frame locks must stay outside identity_lock_.
            const auto cleared = candidate->cache_.clear();
            smp::ScopedSpinLock guard(identity_lock_);
            if (cleared)
            {
                candidate->dequeue();
                retire_locked(*candidate);
                return candidate;
            }
            candidate->phase_ = Ext4Node::Phase::linked;
            candidate = next;
        }
        if (!pool && grow_nodes())
        {
            return vacant_[0];
        }
    }
    return nullptr;
}

Result<Ext4Node*> Ext4FileSystem::node(u32 ino, std::string_view name, bool system, bool retained, bool exposed)
{
    const auto acquire = [&](Ext4Node& node) -> Result<Ext4Node*>
    {
        if (node.phase_ != Ext4Node::Phase::linked)
        {
            return io_status(corrupt());
        }
        if (retained)
        {
            if (auto status = node.retain_locked(); !status)
            {
                return status;
            }
        }
        if (exposed)
        {
            if (auto status = node.expose_locked(); !status)
            {
                return status;
            }
        }
        return &node;
    };
    OK_PATH_COUNT(node_locks);
    Ext4Node* existing;
    {
        smp::ScopedSpinLock guard(identity_lock_);
        if (!ino || ino > inodes_)
        {
            if (!failed_)
            {
                ext4_detail::latch_record.note(ext4_detail::latch_site::node, "ext4 inode number out of range");
            }
            failed_ = true;
            return corrupt();
        }
        existing = find_locked(ino);
        if (existing && (existing->phase_ != Ext4Node::Phase::linked || system || !existing->reserved_))
        {
            return acquire(*existing);
        }
    }
    auto* slot = reserve_node(system);
    if (!slot)
    {
        return Status::no_memory("ext4 node cache capacity exceeded");
    }
    smp::ScopedSpinLock guard(identity_lock_);
    if (existing)
    {
        // Sharing a service's identity must not pin a reserve slot for an
        // ordinary caller. Transfer the reserve without moving the node.
        slot->dequeue();
        slot->reserved_ = true;
        slot->enqueue(vacant_[1]);
        existing->reserved_ = false;
        if (existing->previous_)
        {
            existing->dequeue();
            existing->enqueue(idle_[0]);
        }
        return acquire(*existing);
    }
    if (auto status = slot->name_.assign(name); !status)
    {
        return status;
    }
    publish_locked(*slot, ino);
    slot->enqueue(idle_[slot->reserved_]);
    return acquire(*slot);
}

Metadata Ext4FileSystem::metadata(const Inode& node) const
{
    const auto* p = node.data();
    const auto mode = r16(p);
    return Metadata{
        .type = (mode & mode_type_mask) == mode_directory ? NodeType::directory
                : (mode & mode_type_mask) == mode_symlink ? NodeType::symlink
                : (mode & mode_type_mask) == mode_fifo    ? NodeType::fifo
                : (mode & mode_type_mask) == mode_socket  ? NodeType::socket
                                                          : NodeType::regular,
        .size = file_size(p),
        .mode = mode,
        .uid = r16(p + 2) | (static_cast<u32>(r16(p + 120)) << 16),
        .gid = r16(p + 24) | (static_cast<u32>(r16(p + 122)) << 16),
        .link_count = r16(p + 26),
        .block_size = block_size_,
        .blocks = r32(p + 28)
    };
}

Metadata Ext4Node::metadata() const
{
    const auto result = query_metadata();
    return result ? result.value() : Metadata{};
}

Result<Metadata> Ext4Node::query_metadata_active() const
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    FileAttributes times;
    auto data = fs_->inode(ino_, &times);
    if (!data)
    {
        return data.status();
    }
    auto metadata = fs_->metadata(data.value());
    if ((!metadata.link_count && phase_ == Phase::linked) || (metadata.type == NodeType::symlink && !metadata.size))
    {
        return fs_->io_status(corrupt());
    }
    metadata.provider = {ProviderType::ext4, !fs_->writable_};
    if (fs_->maintained())
    {
        metadata.attributes = times;
        metadata.attributes.access.source = metadata.attributes.modification.source =
            metadata.attributes.change.source = TimestampSource::maintained_ext4;
    }
    metadata.attributes.inode = ino_;
    metadata.attributes.mark(Attribute::inode);
    auto allocation = fs_->allocated_sectors(data.value());
    if (allocation)
    {
        metadata.blocks = allocation.value();
        metadata.attributes.mark(Attribute::blocks512);
    }
    else if (allocation.status().code() != StatusCode::unsupported)
    {
        return fs_->io_status(allocation.status());
    }
    if (!fs_->writable_ && !fs_->maintained())
    {
        if (auto status = fs_->validate_times(data.value(), &metadata.attributes); !status)
        {
            return status;
        }
    }
    return metadata;
}

Result<u64> Ext4FileSystem::allocated_sectors(const Inode& record) const
{
    return ext4_allocated_blocks512(
        std::span{record}.first(inode_size_),
        block_size_,
        blocks_,
        [&](u32 start, u32 count) { return data_range(start, count); }
    );
}

// The caller holds mapped_file and the description. Keep the entire
// chunk under one provider admission, including both user leaves.
Result<usize> Ext4Node::transfer(Node& node, usize offset, mapped::Transfer& transfer)
{
    auto& self = static_cast<Ext4Node&>(node);
    auto& fs = *self.fs_;
    if (!transfer.size || transfer.size > 4096 - offset % 4096 || !fs.write_back())
    {
        return transfer.decline();
    }
    if (transfer.writing)
    {
        return self.write_counted(offset, {}, false, &transfer);
    }
    if (mapped::operations && (!mapped::operations->present || mapped::operations->present(node)))
    {
        return transfer.decline();
    }
    return fs.operation(
        &self,
        [&]() -> Result<usize>
        {
            const bool cached = fs.io_ino_ == self.ino_ && !fs.failed_ && !fs.report_.frozen;
            auto record = cached ? Result<Ext4FileSystem::Inode>{fs.io_record_} : fs.inode(self.ino_);
            if (!record)
            {
                return record.status();
            }
            auto& data = record.value();
            if ((r16(data.data()) & mode_type_mask) != mode_regular || fs.is_inline(data))
            {
                return transfer.decline();
            }
            // Preserve the corruption checks of the separate stat query.
            if (auto allocation = fs.allocated_sectors(data);
                !allocation && allocation.status().code() != StatusCode::unsupported)
            {
                return fs.io_status(allocation.status());
            }
            if (!cached && !fs.maintained())
            {
                fs.io_record_ = data;
                fs.io_ino_ = self.ino_;
            }
            const auto size = file_size(data.data());
            const usize count = offset >= size ? 0 : (size - offset < transfer.size ? size - offset : transfer.size);
            if (!count)
            {
                if (auto status = fs.access_event(self.ino_, data); !status)
                {
                    return status;
                }
                return usize{0};
            }
            auto frame = fs.cache_page(self, self.ino_, data, offset / 4096, true);
            if (!frame)
            {
                return frame.status();
            }
            if (auto status = fs.access_event(self.ino_, data); !status)
            {
                return status;
            }
            auto* bytes = reinterpret_cast<std::byte*>(frame.value().address);
            if (!transfer.copy(transfer.context, {bytes + offset % 4096, count}))
            {
                return transfer.decline();
            }
            OK_PATH_COUNT(direct_copies);
            return count;
        }
    );
}

Result<usize> Ext4Node::read_active(usize offset, std::span<std::byte> out) const
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (fs_->io_ino_ == ino_ && !fs_->failed_ && !fs_->report_.frozen && !out.empty())
    {
        const auto size = file_size(fs_->io_record_.data());
        if (offset >= size)
        {
            return usize{0};
        }
        const auto length = out.size() < size - offset ? out.size() : size - offset;
        if (fs_->resident(*const_cast<Ext4Node*>(this), offset, out.first(length)))
        {
            return length;
        }
    }
    FileAttributes times;
    auto* relative = fs_->timestamps_ == Ext4TimestampPolicy::relatime ? &times : nullptr;
    auto data = fs_->inode(ino_, relative);
    if (!data)
    {
        return data.status();
    }
    if ((r16(data.value().data()) & mode_type_mask) == mode_symlink)
    {
        auto output = fs_->read_symlink(data.value(), offset, out);
        if (output && !out.empty())
        {
            if (auto status = fs_->access_event(ino_, data.value(), relative); !status)
            {
                return status;
            }
        }
        return output;
    }
    if ((r16(data.value().data()) & mode_type_mask) == mode_directory)
    {
        return Status::is_directory();
    }
    if ((r16(data.value().data()) & mode_type_mask) != mode_regular)
    {
        return Status::invalid_argument("not a regular file");
    }
    const auto size = file_size(data.value().data());
    const usize length = offset >= size ? 0 : (out.size() < size - offset ? out.size() : size - offset);
    if (auto status = fs_->read_regular(*const_cast<Ext4Node*>(this), data.value(), offset, out.first(length)); !status)
    {
        return status;
    }
    if (!fs_->maintained() && fs_->write_back() && !fs_->is_inline(data.value()))
    {
        fs_->io_ino_ = ino_;
        fs_->io_record_ = data.value();
        return length;
    }
    if (!out.empty())
    {
        if (auto status = fs_->access_event(ino_, data.value(), relative); !status)
        {
            return status;
        }
    }
    return length;
}

Status Ext4Node::read_image(usize offset, ImageBuffers buffers) const
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    return fs_->operation(
        this,
        [&]() -> Status
        {
            if (!ino_)
            {
                return Status::not_found("ext4 node was removed");
            }
            FileAttributes times;
            auto* relative = fs_->timestamps_ == Ext4TimestampPolicy::relatime ? &times : nullptr;
            auto data = fs_->inode(ino_, relative);
            if (!data)
            {
                return data.status();
            }
            if ((r16(data.value().data()) & mode_type_mask) != mode_regular)
            {
                return Status::invalid_argument("not a regular file");
            }
            const auto size = file_size(data.value().data());
            const auto begin = offset;
            for (auto buffer : buffers)
            {
                if (offset > size || buffer.size() > size - offset)
                {
                    return Status::invalid_argument("truncated executable");
                }
                if (auto status = fs_->read_regular(*const_cast<Ext4Node*>(this), data.value(), offset, buffer);
                    !status)
                {
                    return status;
                }
                if (cache_.bound() && mapped::operations)
                {
                    mapped::operations->read(*this, offset, buffer);
                }
                offset += buffer.size();
            }
            return offset == begin ? Status{} : fs_->access_event(ino_, data.value(), relative);
        }
    );
}

Status Ext4FileSystem::read_regular(Ext4Node& node, const Inode& record, usize offset, std::span<std::byte> out)
{
    if (is_inline(record))
    {
        std::array<std::byte, 512> bytes{};
        auto total = inline_bytes(record, bytes);
        if (!total)
        {
            return total.status();
        }
        if (file_size(record.data()) > total.value())
        {
            return io_status(corrupt());
        }
        if (!out.empty())
        {
            bulk::copy(out.data(), bytes.data() + offset, out.size());
        }
        return {};
    }
    if (write_back() && !out.empty())
    {
        return cache_read(node, node.ino_, record, offset, out);
    }
    usize done = 0;
    while (done < out.size())
    {
        const auto position = offset + done;
        auto physical = map(record, static_cast<u32>(position / block_size_), node.ino_);
        if (!physical)
        {
            return physical.status();
        }
        Ext4FileSystem::Block buffer{};
        if (physical.value())
        {
            if (auto status = read_block(physical.value(), buffer); !status.ok())
            {
                return status;
            }
        }
        const auto within = position % block_size_;
        auto length = block_size_ - within;
        if (length > out.size() - done)
        {
            length = out.size() - done;
        }
        bulk::copy(out.data() + done, buffer.data() + within, length);
        done += length;
    }
    return {};
}

Status Ext4Node::write_active(usize offset, std::span<const std::byte> input, WritePrefix* prefix)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    const bool cached = fs_->io_ino_ == ino_ && !fs_->failed_ && !fs_->report_.frozen;
    auto data = cached ? Result<Ext4FileSystem::Inode>{fs_->io_record_} : fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    auto& node = data.value();
    if ((r16(node.data()) & mode_type_mask) != mode_regular)
    {
        return Status::invalid_argument("not a regular file");
    }
    if (auto status = fs_->writable(node); !status.ok())
    {
        return status;
    }
    auto* transfer = prefix ? prefix->transfer : nullptr;
    const usize length = transfer ? transfer->size : input.size();
    if (offset > 0xffffffffu || length > 0xffffffffu - offset)
    {
        return Status::overflow("ext4 file too large");
    }
    if (!length)
    {
        return Status::success();
    }
    const bool converting = fs_->is_inline(node);
    if (transfer && (converting || offset > file_size(node.data())))
    {
        return transfer->decline();
    }
    // cache_write reserves the page before its first allocation.
    if (converting || !fs_->write_back() || offset > file_size(node.data()))
    {
        const auto first_blocks = fs_->write_back() ? 4096 / fs_->block_size_ : 1;
        if (auto status = fs_->journal_reserve(credits::write(first_blocks, converting), converting ? 1 : 0); !status)
        {
            return status;
        }
        if (converting)
        {
            if (auto status = fs_->inline_expand(ino_, node); !status)
            {
                return status;
            }
        }
    }
    // Uncounted writes cannot report a partial prefix on capacity failure.
    if (!fs_->durable() && (fs_->maintained() || !prefix))
    {
        if (auto status = fs_->preflight_write(node, offset, input.size()); !status)
        {
            return status;
        }
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget target{
        &node,
        Ext4TimestampFields::modification | Ext4TimestampFields::change,
        true
    };
    if (auto status = fs_->prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_, fs_->maintained());

    if (fs_->write_back())
    {
        // Only fresh blocks go home before the log. Overwrites wait for commit.
        if (offset > file_size(node.data()))
        {
            if (auto status = fs_->cache_zero_tail(*this, ino_, node); !status.ok())
            {
                return status;
            }
        }
        if (auto status = fs_->cache_write(*this, ino_, node, offset, input, prefix); !status.ok())
        {
            return status;
        }
        mutation.committed = true;
        return Status::success();
    }
    if (fs_->durable() && fs_->transaction_count_)
    {
        // Written through, an overwrite lands in place at once: earlier
        // operations of the batch commit first, so a crash never pairs it
        // with metadata older than the write.
        const auto last = static_cast<u32>((offset + input.size() - 1) / fs_->block_size_);
        for (u32 logical = static_cast<u32>(offset / fs_->block_size_); logical <= last; ++logical)
        {
            auto mapped = fs_->map(node, logical, ino_);
            if (!mapped)
            {
                return mapped.status();
            }
            if (mapped.value())
            {
                if (auto status = fs_->journal_commit(); !status)
                {
                    return status;
                }
                fs_->undo_begin();
                break;
            }
        }
    }
    if (offset > file_size(node.data()))
    {
        if (auto status = fs_->zero_tail(node); !status.ok())
        {
            return status;
        }
    }
    usize done = 0;
    while (done < input.size())
    {
        const auto position = offset + done;
        const auto logical = static_cast<u32>(position / fs_->block_size_);
        u32 reservation{};
        auto mapped = fs_->map(node, logical, ino_, false, nullptr, &reservation);
        if (!mapped)
        {
            return mapped.status();
        }
        auto physical = mapped.value();
        Ext4FileSystem::Block buffer{};
        // Only a complete block and its inode may cross a checkpoint.
        if (auto status = fs_->journal_reserve(physical ? 1 : credits::write(1)); !status)
        {
            return status;
        }
        if (reservation && fs_->durable())
        {
            if (auto status = fs_->extent_punch(ino_, node, logical, logical + 1, reservation); !status)
            {
                return status;
            }
            physical = reservation;
        }
        else if (!physical && fs_->durable())
        {
            if (auto status = fs_->reserve_blocks(8); !status)
            {
                return status;
            }
            auto allocation = fs_->allocate(false);
            if (!allocation)
            {
                return allocation.status();
            }
            physical = allocation.value();
            if (auto status = fs_->extent_insert(ino_, node, logical, physical); !status.ok())
            {
                return status;
            }
        }
        else if (!physical)
        {
            auto allocation = fs_->allocate(false);
            if (!allocation)
            {
                return allocation.status();
            }
            physical = allocation.value();
            if (auto status = fs_->append(node, logical, physical); !status.ok())
            {
                if (!fs_->failed_)
                {
                    static_cast<void>(fs_->free_number(physical, false));
                }
                return status;
            }
        }
        else if (auto status = fs_->read_block(physical, buffer); !status.ok())
        {
            return status;
        }
        const auto within = position % fs_->block_size_;
        auto length = fs_->block_size_ - within;
        if (length > input.size() - done)
        {
            length = input.size() - done;
        }
        bulk::copy(buffer.data() + within, input.data() + done, length);
        const auto old_size = file_size(node.data());
        const auto end = position + length;
        if (end > old_size)
        {
            w32(node.data() + 4, static_cast<u32>(end));
        }
        // Stage reversible metadata before an in-place overwrite. Legacy
        // publishes the inode directly, so its data must still go first.
        if (fs_->durable())
        {
            if (auto status = fs_->save_inode(ino_, node); !status)
            {
                return status;
            }
        }
        if (auto status = fs_->write_data_block(physical, buffer); !status)
        {
            return status;
        }
        if (prefix)
        {
            prefix->observe(fs_->report_.commits);
        }
        if (prefix && fs_->durable() && prefix->visible == done && mapped.value() && position < old_size)
        {
            prefix->visible += end > old_size ? old_size - position : length;
        }
        if (!fs_->durable())
        {
            if (auto status = fs_->save_inode(ino_, node); !status)
            {
                // Only an existing mapping inside the old EOF survived.
                if (prefix && mapped.value() && position < old_size)
                {
                    prefix->accepted = done + (end > old_size ? old_size - position : length);
                }
                return status;
            }
        }
        done += length;
        if (prefix)
        {
            if (fs_->durable())
            {
                fs_->undo_checkpoint();
            }
            prefix->accepted = done;
        }
    }
    mutation.committed = true;
    return Status::success();
}

Status Ext4Node::allocate_range(usize offset, usize end, u32 mode)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (offset >= end)
    {
        return Status::invalid_argument("empty ext4 allocation range");
    }
    if (mode != 0 && mode != 1 && mode != 3 && mode != 16 && mode != 17)
    {
        return Status::unsupported("unsupported ext4 allocation mode");
    }
    if (end > 0xffffffffu)
    {
        return Status::overflow("ext4 file too large");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    if (cache_.bound() && mapped::operations && (!mapped::operations->present || mapped::operations->present(*this)))
    {
        return Status::unsupported("ext4 range has live mapped pages");
    }
    return fs_->operation(this, [&] { return fs_->change_range(*this, offset, end, mode); });
}

Status Ext4FileSystem::change_range(Ext4Node& owner, usize offset, usize end, u32 mode)
{
    if (!durable())
    {
        return Status::unsupported("ext4 range changes require a journal");
    }
    // Place delayed allocations before reading the inode. No pressure commit is allowed
    // between the first bitmap change and the final inode image.
    if (transaction_count_ || report_.dirty_pages)
    {
        if (auto status = data_flush(); !status)
        {
            return status;
        }
    }
    undo_begin();
    const auto ino = owner.ino_;
    auto record = inode(ino);
    if (!record)
    {
        return record.status();
    }
    auto& node = record.value();
    if ((r16(node.data()) & mode_type_mask) != mode_regular)
    {
        return Status::invalid_argument("not a regular file");
    }
    if (auto status = writable(node); !status)
    {
        return status;
    }
    const bool punch = mode & 2, zero = mode & 16;
    const u32 old = file_size(node.data());
    const bool grow = !(mode & 1) && end > old;
    TimestampEvent event;
    const TimestampTarget target{&node, Ext4TimestampFields::modification | Ext4TimestampFields::change};
    if (auto status = prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }

    if (owner.cache_.bound())
    {
        if (auto status = cache_truncate(owner, ino, node, 0); !status)
        {
            return status;
        }
    }
    if (auto status = inline_expand(ino, node); !status)
    {
        return status;
    }
    const auto first = static_cast<u32>(offset / block_size_);
    const auto last = static_cast<u32>((end - 1) / block_size_);
    const auto clear = [&](u32 block, usize begin, usize stop) -> Status
    {
        Block data{};
        if (begin || stop != block_size_)
        {
            if (auto status = read_block(block, data); !status)
            {
                return status;
            }
            bulk::fill(data.data() + begin, 0, stop - begin);
        }
        // An overwrite must be reversible even after earlier blocks succeeded.
        return write_block(block, data);
    };
    if (grow && old % block_size_)
    {
        const auto tail = map(node, old / block_size_, ino);
        if (!tail)
        {
            return tail.status();
        }
        if (tail.value())
        {
            if (auto status = clear(tail.value(), old % block_size_, block_size_); !status)
            {
                return status;
            }
        }
    }
    if (punch)
    {
        const u32 begin = first + (offset % block_size_ != 0);
        const auto stop = static_cast<u32>(end / block_size_);
        if (begin < stop)
        {
            if (auto status = extent_punch(ino, node, begin, stop); !status)
            {
                return status;
            }
        }
    }
    for (u32 logical = first; logical <= last; ++logical)
    {
        const usize begin = logical == first ? offset % block_size_ : 0;
        const usize stop = logical == last ? (end - 1) % block_size_ + 1 : block_size_;
        if (punch && !begin && stop == block_size_)
        {
            // Only the two partial edges need a read-modify-write.
            if (logical < last)
            {
                logical = last - 1;
            }
            continue;
        }
        u32 reservation{};
        auto block = map(node, logical, ino, false, nullptr, &reservation);
        if (!block)
        {
            return block.status();
        }
        if (!block.value() && !reservation && !punch)
        {
            auto fresh = allocate(false);
            if (!fresh)
            {
                return fresh.status();
            }
            const bool unwritten = !grow && u64{logical} * block_size_ >= old;
            if (auto status = extent_insert(ino, node, logical, fresh.value(), unwritten); !status)
            {
                return status;
            }
            if (unwritten)
            {
                continue;
            }
            // Even a partial allocation must expose only initialized bytes.
            if (auto status = write_data_block(fresh.value(), Block{}); !status)
            {
                return status;
            }
        }
        else if (block.value() && (zero || punch))
        {
            if (auto status = clear(block.value(), begin, stop); !status)
            {
                return status;
            }
        }
    }
    if (grow)
    {
        w32(node.data() + 4, static_cast<u32>(end));
    }
    if (auto status = save_inode(ino, node); !status)
    {
        return status;
    }
    if (!journal_fits(transaction_count_))
    {
        return Status::no_space("ext4 range exceeds journal space");
    }
    return journal_commit();
}

Status Ext4Node::truncate_active(usize size)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    if ((r16(data.value().data()) & mode_type_mask) != mode_regular)
    {
        return Status::invalid_argument("not a regular file");
    }
    if (auto status = fs_->writable(data.value()); !status)
    {
        return status;
    }
    if (size > 0xffffffffu)
    {
        return Status::overflow("ext4 file too large");
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget target{
        &data.value(),
        Ext4TimestampFields::modification | Ext4TimestampFields::change
    };
    if (auto status = fs_->prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_, fs_->maintained());
    if (auto status = fs_->resize(*this, data.value(), size, SyncScope::current(this)); !status)
    {
        return status;
    }
    mutation.committed = true;
    return Status::success();
}

FilePageCache* Ext4Node::page_cache()
{
    if (!fs_ || fs_->gate_.owned_by_current_cpu())
    {
        return nullptr;
    }
    const mapped::Hold hold(cache_.bound());
    return cache_.bound() && !fs_->report_.frozen ? &cache_ : nullptr;
}

Status Ext4Node::sync()
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("ext4 backend operation is active");
    }
    const mapped::Hold hold(cache_.bound());
    const bool mappings =
        cache_.bound() && mapped::operations && (!mapped::operations->present || mapped::operations->present(*this));
    if (mappings)
    {
        if (auto status = fs_->prepare_mapped(this); !status)
        {
            return status;
        }
    }
    const auto transfer = mappings ? mapped::flush(fs_, mapped::Flush::sync, this) : Status{};
    if (auto* ticket = SyncScope::current(this))
    {
        ticket->barrier = !mappings;
    }
    // A parked barrier returns only its own result. Preserve a transfer error here.
    const auto barrier =
        fs_->operation(this, [&] { return fs_->sync_active(transfer ? SyncScope::take(this) : nullptr); });
    return transfer || (!barrier && mapped::can_drop(transfer)) ? barrier : transfer;
}

Status Ext4Node::sync_persistent()
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    // A non-journalled or read-only volume must never turn its ordinary sync
    // into persistent-storage admission (fs::Node::sync_persistent).
    if (!fs_->durable() || !fs_->writable_)
    {
        return Status::unsupported("persistent sync requires a writable durable ext4 volume");
    }
    // The durable sync_active is journal_quiesce: ordered data written back,
    // the open batch committed, the log checkpointed and emptied,
    // then a final checked device FLUSH even if orphan recovery is pending.
    return sync();
}

Status Ext4Node::retain_locked()
{
    if (phase_ != Phase::linked && !(phase_ == Phase::detached && references_))
    {
        return Status::not_found("ext4 node identity is no longer retainable");
    }
    if (references_ == ~u32{0})
    {
        return Status::overflow("ext4 node reference count exceeded");
    }
    dequeue();
    ++references_;
    return Status::success();
}

Status Ext4Node::retain()
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    smp::ScopedSpinLock guard(fs_->identity_lock_);
    return retain_locked();
}

Status Ext4Node::expose_locked()
{
    if (phase_ != Phase::linked && !(phase_ == Phase::detached && references_))
    {
        return Status::not_found("ext4 node identity cannot be exposed");
    }
    dequeue();
    borrowed_identity_exposed_ = true;
    return {};
}

Status Ext4Node::expose_borrowed_identity()
{
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    smp::ScopedSpinLock guard(fs_->identity_lock_);
    return expose_locked();
}

bool Ext4Node::sole_reference(const Node& node)
{
    const auto& self = static_cast<const Ext4Node&>(node);
    smp::ScopedSpinLock guard(self.fs_->identity_lock_);
    return self.references_ == 1;
}

Status Ext4Node::check_mapping_write(Node& node, usize offset, usize size)
{
    auto& self = static_cast<Ext4Node&>(node);
    auto& fs = *self.fs_;
    return fs.operation(
        &self,
        [&]() -> Status
        {
            const auto data = fs.inode(self.ino_);
            if (!data)
            {
                return data.status();
            }
            const auto& inode = data.value();
            if (auto status = fs.writable(inode); !status || fs.is_inline(inode))
            {
                return status;
            }
            // Write-back includes the whole last page up to EOF.
            for (usize at = 0; at < size && offset + at < file_size(inode.data()); at += fs.block_size_)
            {
                if (auto block = fs.map(inode, static_cast<u32>((offset + at) / fs.block_size_), self.ino_, true);
                    !block)
                {
                    return block.status();
                }
            }
            return {};
        }
    );
}

Result<u32> Ext4Node::mapped_data_lost(Node& node)
{
    auto& self = static_cast<Ext4Node&>(node);
    auto& fs = *self.fs_;
    return fs.operation(
        &self,
        [&]() -> Result<u32>
        {
            // The file barrier may have just cleared the on-disk flag.
            if (auto status = fs.set_recovery_flag(true); !status)
            {
                return status;
            }
            smp::ScopedSpinLock guard(fs.identity_lock_);
            fs.report_.data_lost = true;
            return self.ino_;
        }
    );
}

Status Ext4Node::release()
{
    std::optional<notify::Batch> batch;
    if (!fs_)
    {
        return Status::not_found("ext4 node has no owner");
    }
    {
        smp::ScopedSpinLock guard(fs_->identity_lock_);
        if (!references_)
        {
            return Status::invalid_argument("ext4 unbalanced release");
        }
        --references_; // Consumed even if later cleanup fails.
        // An active gate, here or on another CPU, drains this node when it
        // finishes: its holder checks for detached nodes under this lock
        // before it opens the gate.
        if (!references_ && phase_ == Phase::linked && !borrowed_identity_exposed_)
        {
            enqueue(fs_->idle_[reserved_]);
        }
        if (references_ || phase_ != Phase::detached)
        {
            return {};
        }
        if (fs_->pending_removal_ && fs_->pending_removal_->victim.inode == ino_)
        {
            fs_->pending_removal_->dead = true;
        }
        else if (notify::watches.load(std::memory_order_acquire))
        {
            batch.emplace();
        }
    }
    // A detached node with no references cannot be retained or reused
    // until this release puts it on the ready list.
    if (batch)
    {
        const notify::Lock::Guard hold(notify::lock);
        batch->emit({fs_, ino_}, notify::delete_self);
    }
    {
        smp::ScopedSpinLock guard(fs_->identity_lock_);
        enqueue(fs_->ready_);
        ++fs_->ready_detached_;
        if (!fs_->gate_.try_enter())
        {
            return {};
        }
    }
    if (fs_->checkpoint_.phase != Ext4FileSystem::Phase::idle)
    {
        // The checkpoint finisher will drain this orphan.
        fs_->gate_.leave();
        return {};
    }
    // The gate was free: this inline cleanup is an operation of its own.
    fs_->set_cache_busy(true);
    fs_->undo_begin();
    return fs_->finish_operation();
}

Node* Ext4Node::lookup(std::string_view name)
{
    const auto result = lookup_child(name);
    return result ? result.value() : nullptr;
}

Result<Node*> Ext4Node::lookup_active(std::string_view name, bool retained, bool exposed)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (name.size() > max_name_length)
    {
        return Status::name_too_long("ext4 name exceeds 255 bytes");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    auto found = fs_->child(ino_, data.value(), name);
    if (!found)
    {
        if (found.status().code() == StatusCode::not_found)
        {
            return static_cast<Node*>(nullptr);
        }
        return found.status();
    }
    if (!found.value() || found.value() > fs_->inodes_)
    {
        return fs_->io_status(corrupt());
    }
    auto node = fs_->node(found.value(), name, LookupCaller::system(), retained, exposed);
    if (!node)
    {
        return node.status();
    }
    return static_cast<Node*>(node.value());
}

Status Ext4Node::create(std::string_view name, NodeType type)
{
    auto result =
        create_child_retained(name, {type, type == NodeType::directory ? 0755u : 0644u, default_uid, default_gid});
    return result ? result.value()->release() : result.status();
}

Result<Node*> Ext4Node::create_active(
    std::string_view name,
    const InitialNodeAttributes& attributes,
    bool retained,
    const ResolveContext& context
)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    const auto type = attributes.type;
    if (auto status = name_status(name, "unsupported ext4 node"); !status)
    {
        return status;
    }
    // These inodes have no extent tree.
    const bool special = type == NodeType::socket || type == NodeType::fifo;
    if ((type != NodeType::regular && type != NodeType::directory && !special)
        || (attributes.mode & ~mode_permission_mask))
    {
        return Status::invalid_argument("unsupported ext4 node");
    }
    if (type == NodeType::socket && !fs_->durable())
    {
        return Status::unsupported("ext4 socket inodes need the durable writer");
    }
    auto parent = fs_->inode(ino_);
    if (!parent)
    {
        return parent.status();
    }
    if ((r16(parent.value().data()) & mode_type_mask) != mode_directory)
    {
        return Status::not_directory("ext4 creation parent is not a directory");
    }
    if (auto status = entry_access(context, fs_->metadata(parent.value())); !status)
    {
        return status;
    }
    if (auto status = fs_->writable(parent.value()); !status.ok())
    {
        return status;
    }
    if (!r16(parent.value().data() + 26))
    {
        return Status::not_found("ext4 creation parent is unlinked");
    }
    Ext4FileSystem::DirectoryEdit edit;
    // Inline expansion and htree insertion choose their own destination.
    auto* plan = fs_->is_inline(parent.value()) || (fs_->durable() && (r32(parent.value().data() + 32) & index_flag))
                     ? nullptr
                     : &edit;
    auto exists = fs_->find(ino_, parent.value(), name, plan);
    if (exists)
    {
        return Status::already_exists("ext4 node exists");
    }
    if (exists.status().code() != StatusCode::not_found)
    {
        return exists.status();
    }
    const bool directory = type == NodeType::directory;
    if (directory && r16(parent.value().data() + 26) == 65535)
    {
        return Status::link_limit("ext4 directory link count exceeded");
    }

    // Namespace calls are serialized. Reserve the stable result before any
    // allocation; a successful publication must not need another lookup.
    auto* result = fs_->reserve_node(user::is_system_uid(context.credentials.uid));
    if (!result)
    {
        return Status::no_memory("ext4 node cache capacity exceeded");
    }
    if (auto status = result->name_.assign(name); !status)
    {
        return status;
    }

    const auto parent_blocks = file_size(parent.value().data()) / fs_->block_size_;
    const bool grow_parent = !edit.physical;
    if (!fs_->durable() && grow_parent && parent_blocks >= 0xffffffffu / fs_->block_size_)
    {
        return Status::no_space("ext4 directory size capacity exceeded");
    }

    Ext4FileSystem::Inode data{};
    w16(data.data(), static_cast<u16>(mode_for(type, attributes.mode)));
    w16(data.data() + 2, static_cast<u16>(attributes.uid));
    w16(data.data() + 24, static_cast<u16>(attributes.gid));
    w16(data.data() + 120, static_cast<u16>(attributes.uid >> 16));
    w16(data.data() + 122, static_cast<u16>(attributes.gid >> 16));
    w16(data.data() + 26, directory ? 2 : 1);
    if (!special)
    {
        w32(data.data() + 32, extents_flag);
        w16(data.data() + 40, extent_magic);
        w16(data.data() + 44, 4);
    }
    if (fs_->durable())
    {
        if (fs_->inode_size_ == 256)
        {
            w16(data.data() + 128, fs_->extra_isize_);
        }
    }
    else if (fs_->maintained())
    {
        if (fs_->inode_size_ == 256)
        {
            w16(data.data() + 128, 16);
        }
        auto available_inode = fs_->available_number(true);
        if (!available_inode)
        {
            return available_inode.status().code() == StatusCode::no_memory
                       ? Status::no_space(available_inode.status().message())
                       : available_inode.status();
        }
        u32 after = 0;
        if (directory)
        {
            auto available = fs_->available_number(false);
            if (!available)
            {
                return available.status().code() == StatusCode::no_memory
                           ? Status::no_space(available.status().message())
                           : available.status();
            }
            after = available.value();
        }
        auto insertion = grow_parent ? fs_->preflight_insert(parent.value(), name, after) : Result<u32>{0};
        if (!insertion)
        {
            return insertion.status().code() == StatusCode::no_memory
                           || insertion.status().code() == StatusCode::overflow
                       ? Status::no_space(insertion.status().message())
                       : insertion.status();
        }
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget times[]{
        {&parent.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change},
        {&data, Ext4TimestampFields::all, true}
    };
    if (auto status = fs_->prepare_event(event, times); !status)
    {
        return status;
    }

    if (auto status = fs_->journal_reserve(credits::create, credits::insert_allocations + 1); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_);
    const auto storage_status = [](Status status)
    { return status.code() == StatusCode::no_memory ? Status::no_space(status.message()) : status; };
    if (fs_->durable())
    {
        // One transaction: a failure anywhere aborts every staged block.
        auto allocated = fs_->allocate(true, directory);
        if (!allocated)
        {
            return storage_status(allocated.status());
        }
        const auto ino = allocated.value();
        if (directory)
        {
            auto allocation = fs_->allocate(false);
            if (!allocation)
            {
                return storage_status(allocation.status());
            }
            if (auto status = fs_->extent_insert(ino, data, 0, allocation.value()); !status.ok())
            {
                return status;
            }
            w32(data.data() + 4, fs_->block_size_);
            Ext4FileSystem::Block block{};
            w32(block.data(), ino);
            w16(block.data() + 4, 12);
            block[6] = std::byte{1};
            block[7] = std::byte{2};
            block[8] = std::byte{'.'};
            w32(block.data() + 12, ino_);
            w16(block.data() + 16, static_cast<u16>(fs_->directory_end() - 12));
            block[18] = std::byte{2};
            block[19] = std::byte{2};
            block[20] = block[21] = std::byte{'.'};
            if (auto status = fs_->write_directory_block(ino, data, allocation.value(), block); !status.ok())
            {
                return status;
            }
        }
        if (auto status = fs_->save_inode(ino, data); !status.ok())
        {
            return status;
        }
        if (auto status = fs_->insert(ino_, parent.value(), name, ino, type, plan); !status.ok())
        {
            return storage_status(status);
        }
        smp::ScopedSpinLock guard(fs_->identity_lock_);
        fs_->publish_locked(*result, ino);
        if (retained)
        {
            if (auto status = result->retain_locked(); !status)
            {
                return fs_->io_status(status);
            }
        }
        else
        {
            if (auto status = result->expose_locked(); !status)
            {
                return fs_->io_status(status);
            }
        }
        mutation.committed = true;
        return static_cast<Node*>(result);
    }
    auto allocated = fs_->allocate(true, directory);
    if (!allocated)
    {
        return storage_status(allocated.status());
    }
    const auto ino = allocated.value();
    u32 child_block = 0, parent_block = 0;
    auto rollback = [&](Status cause)
    {
        // No parent entry has been attempted here. Only successful logical
        // rollback may leave this mount writable; failed I/O forbids cleanup.
        if (fs_->failed_)
        {
            return cause;
        }
        if (parent_block)
        {
            if (auto status = fs_->free_number(parent_block, false); !status.ok())
            {
                return status;
            }
        }
        if (child_block)
        {
            if (auto status = fs_->free_number(child_block, false); !status.ok())
            {
                return status;
            }
        }
        if (auto status = fs_->free_number(ino, true, directory); !status.ok())
        {
            return status;
        }
        mutation.committed = true;
        return storage_status(cause);
    };
    if (directory)
    {
        auto allocation = fs_->allocate(false);
        if (!allocation)
        {
            return rollback(allocation.status());
        }
        child_block = allocation.value();
        if (auto status = fs_->append(data, 0, child_block); !status.ok())
        {
            return rollback(status);
        }
        w32(data.data() + 4, fs_->block_size_);
    }
    if (grow_parent)
    {
        auto allocation = fs_->allocate(false);
        if (!allocation)
        {
            return rollback(allocation.status());
        }
        parent_block = allocation.value();
        if (auto status = fs_->append(parent.value(), parent_blocks, parent_block); !status.ok())
        {
            return rollback(
                status.code() == StatusCode::overflow ? Status::no_space("ext4 directory extent capacity exceeded")
                                                      : status
            );
        }
        w32(parent.value().data() + 4, (parent_blocks + 1) * fs_->block_size_);
        edit.physical = parent_block;
        edit.data = {};
        edit.length = static_cast<u16>(fs_->block_size_);
    }
    if (directory)
    {
        Ext4FileSystem::Block block{};
        w32(block.data(), ino);
        w16(block.data() + 4, 12);
        block[6] = std::byte{1};
        block[7] = std::byte{2};
        block[8] = std::byte{'.'};
        w32(block.data() + 12, ino_);
        w16(block.data() + 16, static_cast<u16>(fs_->block_size_ - 12));
        block[18] = std::byte{2};
        block[19] = std::byte{2};
        block[20] = block[21] = std::byte{'.'};
        if (auto status = fs_->write_block(child_block, block); !status.ok())
        {
            return status;
        }
    }
    if (auto status = fs_->save_inode(ino, data); !status.ok())
    {
        return status;
    }

    auto* entry = edit.data.data() + edit.offset;
    if (edit.used)
    {
        w16(entry + 4, edit.used);
        entry += edit.used;
    }
    w32(entry, ino);
    w16(entry + 4, edit.length - edit.used);
    entry[6] = std::byte(name.size());
    entry[7] = std::byte(directory_type(type));
    for (usize i = 0; i < name.size(); ++i)
    {
        entry[8 + i] = std::byte(name[i]);
    }
    // From this point even a failed write may have published the child. Keep
    // its allocations and enter write-failed state rather than freeing them.
    if (auto status = fs_->write_block(edit.physical, edit.data); !status.ok())
    {
        return status;
    }
    if (directory)
    {
        w16(parent.value().data() + 26, r16(parent.value().data() + 26) + 1);
    }
    if (auto status = fs_->save_inode(ino_, parent.value()); !status.ok())
    {
        return status;
    }
    {
        smp::ScopedSpinLock guard(fs_->identity_lock_);
        fs_->publish_locked(*result, ino);
        if (retained)
        {
            if (auto status = result->retain_locked(); !status)
            {
                return fs_->io_status(status);
            }
        }
        else
        {
            if (auto status = result->expose_locked(); !status)
            {
                return fs_->io_status(status);
            }
        }
    }
    mutation.committed = true;
    return static_cast<Node*>(result);
}

Status Ext4Node::create_symlink_active(
    std::string_view name,
    std::string_view target,
    u32 uid,
    u32 gid,
    const ResolveContext& context
)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (auto status = name_status(name, "invalid symbolic link name"); !status)
    {
        return status;
    }
    if (target.empty() || target.find('\0') != std::string_view::npos)
    {
        return Status::invalid_argument("invalid symbolic link");
    }
    if (target.size() >= fs_->block_size_)
    {
        return Status::name_too_long("ext4 symbolic link target exceeds one block");
    }
    auto parent = fs_->inode(ino_);
    if (!parent)
    {
        return parent.status();
    }
    if ((r16(parent.value().data()) & mode_type_mask) != mode_directory)
    {
        return Status::not_directory("symbolic link parent is not a directory");
    }
    if (auto status = entry_access(context, fs_->metadata(parent.value())); !status)
    {
        return status;
    }
    if (auto status = fs_->writable(parent.value()); !status.ok())
    {
        return status;
    }
    if (!r16(parent.value().data() + 26))
    {
        return Status::not_found("symbolic link parent is unlinked");
    }
    auto existing = fs_->child(ino_, parent.value(), name);
    if (existing)
    {
        return Status::already_exists("symbolic link name exists");
    }
    if (existing.status().code() != StatusCode::not_found)
    {
        return existing.status();
    }
    PathString scratch;
    Ext4FileSystem::Block* contents{};
    if (target.size() >= fast_symlink_capacity)
    {
        auto page = scratch.scratch_page();
        if (!page)
        {
            return page.status();
        }
        contents = page.value();
        contents->fill(std::byte{});
        for (usize i = 0; i < target.size(); ++i)
        {
            (*contents)[i] = std::byte(target[i]);
        }
    }
    Ext4FileSystem::Inode data{};
    w16(data.data(), static_cast<u16>(mode_symlink | 0777));
    w16(data.data() + 2, static_cast<u16>(uid));
    w16(data.data() + 24, static_cast<u16>(gid));
    w16(data.data() + 120, static_cast<u16>(uid >> 16));
    w16(data.data() + 122, static_cast<u16>(gid >> 16));
    w16(data.data() + 26, 1);
    w32(data.data() + 4, static_cast<u32>(target.size()));
    if (fs_->durable())
    {
        if (fs_->inode_size_ == 256)
        {
            w16(data.data() + 128, fs_->extra_isize_);
        }
    }
    else if (fs_->maintained())
    {
        if (fs_->inode_size_ == 256)
        {
            w16(data.data() + 128, 16);
        }
        auto available_inode = fs_->available_number(true);
        if (!available_inode)
        {
            return available_inode.status();
        }
        u32 after = 0;
        if (target.size() >= fast_symlink_capacity)
        {
            auto available = fs_->available_number(false);
            if (!available)
            {
                return available.status();
            }
            after = available.value();
        }
        auto insertion = fs_->preflight_insert(parent.value(), name, after);
        if (!insertion)
        {
            return insertion.status();
        }
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget times[]{
        {&parent.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change},
        {&data, Ext4TimestampFields::all, true}
    };
    if (auto status = fs_->prepare_event(event, times); !status)
    {
        return status;
    }
    if (auto status = fs_->journal_reserve(credits::create, credits::insert_allocations + 1); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_);
    auto allocation = fs_->allocate(true);
    if (!allocation)
    {
        return allocation.status();
    }
    const auto ino = allocation.value();
    u32 physical = 0;
    auto rollback = [&](Status cause)
    {
        // Before publication, ordinary capacity failures can return their own
        // allocations. An I/O failure has an uncertain disk state: stop writing.
        if (fs_->failed_)
        {
            return cause;
        }
        if (physical)
        {
            if (auto status = fs_->free_number(physical, false); !status.ok())
            {
                return status;
            }
        }
        if (auto status = fs_->save_inode(ino, {}); !status.ok())
        {
            return status;
        }
        if (auto status = fs_->free_number(ino, true); !status.ok())
        {
            return status;
        }
        mutation.committed = true;
        return cause;
    };
    if (target.size() < fast_symlink_capacity)
    {
        for (usize i = 0; i < target.size(); ++i)
        {
            data[40 + i] = std::byte(target[i]);
        }
    }
    else
    {
        auto block = fs_->allocate(false);
        if (!block)
        {
            return rollback(block.status());
        }
        physical = block.value();
        w32(data.data() + 28, fs_->block_size_ / 512);
        w32(data.data() + 32, extents_flag);
        w16(data.data() + 40, extent_magic);
        w16(data.data() + 42, 1);
        w16(data.data() + 44, 4);
        w16(data.data() + 56, 1);
        w32(data.data() + 60, physical);
        if (auto status = fs_->write_block(physical, *contents); !status.ok())
        {
            return status;
        }
    }
    if (auto status = fs_->save_inode(ino, data); !status.ok())
    {
        return status;
    }
    if (auto status = fs_->insert(ino_, parent.value(), name, ino, NodeType::symlink); !status.ok())
    {
        return rollback(status);
    }
    mutation.committed = true;
    return Status::success();
}

Status Ext4FileSystem::replace_entry(
    u32 dir,
    Inode& directory,
    std::string_view name,
    u32 ino,
    NodeType type,
    const Location* known
)
{
    if (durable() && !ino)
    {
        return erase_entry(dir, directory, name, nullptr, known);
    }
    // Expansion moves records out of the inode.
    if (is_inline(directory))
    {
        known = nullptr;
    }
    if (auto status = inline_expand(dir, directory); !status)
    {
        return status;
    }
    auto location = known ? Result<Location>{*known} : find(dir, directory, name);
    if (!location)
    {
        return location.status();
    }
    Block block{};
    if (auto status = read_block(location.value().block, block); !status.ok())
    {
        return status;
    }
    auto* entry = block.data() + location.value().offset;
    w32(entry, ino);
    if (ino)
    {
        entry[7] = std::byte(directory_type(type));
    }
    if (durable())
    {
        return write_directory_block(dir, directory, location.value().block, block);
    }
    return write_block(location.value().block, block);
}

// Durable removal merges the record into its predecessor, as Linux does; the
// legacy writer clears the inode number in place.
Status Ext4FileSystem::erase_entry(
    u32 dir,
    Inode& directory,
    std::string_view name,
    DirectoryEdit* edit,
    const Location* known
)
{
    DirectoryEdit current;
    if (known && !is_inline(directory))
    {
        // A rename can change the same block without moving the source.
        if (auto status = read_block(known->block, current.data); !status)
        {
            return status;
        }
        current.physical = known->block;
        current.offset = known->offset;
        current.length = known->length;
        current.previous = known->previous;
        edit = &current;
    }
    if (!edit)
    {
        if (auto status = inline_expand(dir, directory); !status)
        {
            return status;
        }
        if (auto location = find(dir, directory, name, &current); !location)
        {
            return location.status();
        }
        edit = &current;
    }
    auto* bytes = edit->data.data();
    if (durable() && edit->previous < block_size_)
    {
        auto* length = bytes + edit->previous + 4;
        w16(length, static_cast<u16>(r16(length) + edit->length));
    }
    else
    {
        w32(bytes + edit->offset, 0);
    }
    return durable() ? write_directory_block(dir, directory, edit->physical, edit->data)
                     : write_block(edit->physical, edit->data);
}

Result<bool> Ext4FileSystem::empty_directory(u32 dir, const Inode& directory) const
{
    if ((r16(directory.data()) & mode_type_mask) != mode_directory)
    {
        return Status::not_directory("node is not a directory");
    }
    const auto size = directory_size(directory);
    if (!size || size % block_size_)
    {
        return io_status(corrupt());
    }
    for (u32 logical = 0; logical < size / block_size_; ++logical)
    {
        Block block{};
        auto info = directory_block(dir, directory, logical, block);
        if (!info)
        {
            return info.status();
        }
        bool empty = true;
        if (!ext4_detail::walk_dirents(
                block.data(),
                info.value().skip ? 0 : info.value().end,
                [&](const ext4_detail::Dirent& entry)
                {
                    if (entry.inode && entry.name != "." && entry.name != "..")
                    {
                        empty = false;
                    }
                    return empty;
                }
            ))
        {
            return io_status(corrupt());
        }
        if (!empty)
        {
            return false;
        }
    }
    return true;
}

Result<FixedString<name_capacity>> Ext4FileSystem::child_name(u32 dir, const Inode& directory, u32 ino) const
{
    const auto size = directory_size(directory);
    if ((r16(directory.data()) & mode_type_mask) != mode_directory || !size || size % block_size_)
    {
        return io_status(corrupt());
    }
    for (u32 logical = 0; logical < size / block_size_; ++logical)
    {
        Block block{};
        auto info = directory_block(dir, directory, logical, block);
        if (!info)
        {
            return info.status();
        }
        Result<FixedString<name_capacity>> result = Status::not_found("directory has no live parent entry");
        bool found = false;
        if (!ext4_detail::walk_dirents(
                block.data(),
                info.value().skip ? 0 : info.value().end,
                [&](const ext4_detail::Dirent& entry)
                {
                    if (entry.inode != ino || entry.name == "." || entry.name == "..")
                    {
                        return true;
                    }
                    FixedString<name_capacity> name;
                    if (auto status = name.assign(entry.name); !status.ok())
                    {
                        result = status;
                    }
                    else
                    {
                        result = name;
                    }
                    found = true;
                    return false;
                }
            ))
        {
            return io_status(corrupt());
        }
        if (found)
        {
            return result;
        }
    }
    // The caller checked the child's link count and '..' under this gate.
    return io_status(corrupt());
}

Result<PathString> Ext4Node::directory_path_active(const Node& root) const
{
    if (!fs_ || !ino_ || !fs_->owns(root))
    {
        return Status::not_found("directory belongs to another filesystem");
    }
    const auto root_ino = static_cast<const Ext4Node&>(root).ino_;
    PathString suffix;
    u32 current = ino_;
    // Each non-root component consumes at least two bytes of the bounded path.
    for (usize depth = 0; depth < path_capacity / 2; ++depth)
    {
        auto data = fs_->inode(current);
        if (!data)
        {
            return data.status();
        }
        if ((r16(data.value().data()) & mode_type_mask) != mode_directory)
        {
            return Status::not_directory("node is not a directory");
        }
        if (!r16(data.value().data() + 26))
        {
            return Status::not_found("directory has been removed");
        }
        if (current == root_ino)
        {
            return suffix;
        }
        if (current == 2)
        {
            return Status::not_found("directory is outside this root");
        }
        auto parent_number = fs_->child(current, data.value(), "..");
        if (!parent_number)
        {
            return parent_number.status();
        }
        if (parent_number.value() == current)
        {
            return fs_->io_status(corrupt());
        }
        auto parent = fs_->inode(parent_number.value());
        if (!parent)
        {
            return parent.status();
        }
        auto name = fs_->child_name(parent_number.value(), parent.value(), current);
        if (!name)
        {
            return name.status();
        }
        if (auto status = suffix.prepend_component(name.value().view()); !status)
        {
            return status;
        }
        current = parent_number.value();
    }
    return Status::name_too_long("directory ancestry exceeds path capacity");
}

Status Ext4FileSystem::validate_move(u32 source, u32 destination_parent) const
{
    // Follow actual '..' inodes rather than path text. A directory cannot move
    // below itself even when the caller reached the destination through aliases.
    for (u32 steps = 0; steps < inodes_; ++steps)
    {
        if (destination_parent == source)
        {
            return Status::invalid_argument("cannot move a directory into its descendant");
        }
        if (destination_parent == 2)
        {
            return Status::success();
        }
        auto parent = inode(destination_parent);
        if (!parent)
        {
            return parent.status();
        }
        auto next = child(destination_parent, parent.value(), "..");
        if (!next)
        {
            return io_status(next.status());
        }
        if (next.value() == destination_parent)
        {
            return io_status(corrupt());
        }
        destination_parent = next.value();
    }
    return io_status(corrupt());
}

Status Ext4Node::link_active(std::string_view name, Node& target, const ResolveContext& context)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (!fs_->owns(target))
    {
        return Status::cross_device("hard link crosses filesystems");
    }
    if (auto status = name_status(name, "invalid hard link name"); !status)
    {
        return status;
    }
    auto& source = static_cast<Ext4Node&>(target);
    if (!source.ino_)
    {
        return Status::not_found("hard link source was removed");
    }
    auto parent = fs_->inode(ino_);
    if (!parent)
    {
        return parent.status();
    }
    auto data = fs_->inode(source.ino_);
    if (!data)
    {
        return data.status();
    }
    if ((r16(parent.value().data()) & mode_type_mask) != mode_directory)
    {
        return Status::not_directory("hard link destination is not a directory");
    }
    if ((r16(data.value().data()) & mode_type_mask) == mode_directory)
    {
        return Status::permission("directories cannot be hard linked");
    }
    const auto source_type = r16(data.value().data()) & mode_type_mask;
    if (source_type != mode_regular && source_type != mode_symlink)
    {
        return Status::unsupported("hard link source type is unsupported");
    }
    if (auto status = entry_access(context, fs_->metadata(parent.value())); !status)
    {
        return status;
    }
    if (auto status = fs_->writable(parent.value()); !status.ok())
    {
        return status;
    }
    if (auto status = fs_->writable(data.value()); !status.ok())
    {
        return status;
    }
    const auto links = r16(data.value().data() + 26);
    if (!links || !r16(parent.value().data() + 26))
    {
        return Status::not_found("hard link references an unlinked node");
    }
    if (links == 65535)
    {
        return Status::link_limit("ext4 link count exceeded");
    }
    auto existing = fs_->child(ino_, parent.value(), name);
    if (existing)
    {
        return Status::already_exists("hard link name exists");
    }
    if (existing.status().code() != StatusCode::not_found)
    {
        return existing.status();
    }
    if (fs_->maintained() && !fs_->durable())
    {
        auto insertion = fs_->preflight_insert(parent.value(), name);
        if (!insertion)
        {
            return insertion.status();
        }
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget times[]{
        {&parent.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change},
        {&data.value(), Ext4TimestampFields::change}
    };
    if (auto status = fs_->prepare_event(event, times); !status)
    {
        return status;
    }
    if (auto status = fs_->journal_reserve(credits::link, credits::insert_allocations); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_);
    if (auto status = fs_->insert(ino_, parent.value(), name, source.ino_, fs_->metadata(data.value()).type);
        !status.ok())
    {
        return status;
    }
    w16(data.value().data() + 26, links + 1);
    if (auto status = fs_->save_inode(source.ino_, data.value()); !status.ok())
    {
        return status;
    }
    mutation.committed = true;
    return Status::success();
}

Result<bool> Ext4Node::rename_active(
    std::string_view old_name,
    Node& destination,
    std::string_view new_name,
    notify::Change& change,
    const RenameCheck* check
)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (!fs_->owns(destination))
    {
        return Status::cross_device("rename crosses filesystems");
    }
    for (auto name : {old_name, new_name})
    {
        if (auto status = name_status(name, "invalid rename component"); !status)
        {
            return status;
        }
    }
    auto& new_parent = static_cast<Ext4Node&>(destination);
    if (!new_parent.ino_)
    {
        return Status::not_found("rename destination was removed");
    }
    auto from = fs_->inode(ino_);
    if (!from)
    {
        return from.status();
    }
    auto to = ino_ == new_parent.ino_ ? from : fs_->inode(new_parent.ino_);
    if (!to)
    {
        return to.status();
    }
    if ((r16(from.value().data()) & mode_type_mask) != mode_directory
        || (r16(to.value().data()) & mode_type_mask) != mode_directory)
    {
        return Status::not_directory("rename parent is not a directory");
    }
    if (auto status = fs_->writable(from.value()); !status.ok())
    {
        return status;
    }
    if (auto status = fs_->writable(to.value()); !status.ok())
    {
        return status;
    }
    if (!r16(from.value().data() + 26) || !r16(to.value().data() + 26))
    {
        return Status::not_found("rename parent is unlinked");
    }
    auto source_location = fs_->find(ino_, from.value(), old_name);
    if (!source_location)
    {
        if (check && source_location.status().code() == StatusCode::not_found)
        {
            return false;
        }
        return source_location.status();
    }
    auto target_location = fs_->find(new_parent.ino_, to.value(), new_name);
    if (!target_location && target_location.status().code() != StatusCode::not_found)
    {
        return target_location.status();
    }
    const auto source_number = source_location.value().inode;
    const auto target_number = target_location ? target_location.value().inode : 0u;
    const bool same = target_number && target_number == source_number;
    Ext4FileSystem::Inode target{};
    if (check)
    {
        const auto matches = [&](const Node& node, u32 number)
        { return fs_->owns(node) && static_cast<const Ext4Node&>(node).ino_ == number; };
        if (!matches(check->source, source_number)
            || (target_number ? !check->target || !matches(*check->target, target_number) : check->target != nullptr))
        {
            return false;
        }
    }
    if (source_number == 2)
    {
        return Status::busy("cannot rename the root directory");
    }
    auto source = fs_->inode(source_number);
    if (!source)
    {
        return source.status();
    }
    if (auto status = fs_->writable(source.value()); !status.ok())
    {
        return status;
    }
    const auto type = r16(source.value().data()) & mode_type_mask;
    const bool directory = type == mode_directory;
    if (!directory && type != mode_regular && type != mode_symlink && type != mode_socket && type != mode_fifo)
    {
        return Status::unsupported("rename source type unsupported");
    }
    if (!r16(source.value().data() + 26))
    {
        return fs_->io_status(corrupt());
    }
    if (check)
    {
        const auto file = fs_->metadata(source.value());
        if (auto status = entry_access(check->from, fs_->metadata(from.value()), &file); !status)
        {
            return status;
        }
    }
    if (target_number && !same)
    {
        auto found = fs_->inode(target_number);
        if (!found)
        {
            return found.status();
        }
        target = found.value();
    }
    if (check)
    {
        const auto file = fs_->metadata(same ? source.value() : target);
        if (auto status = entry_access(check->to, fs_->metadata(to.value()), target_number ? &file : nullptr); !status)
        {
            return status;
        }
    }
    if (same)
    {
        return true;
    }
    Ext4Node* victim = nullptr;
    if (target_number)
    {
        const bool target_directory = (r16(target.data()) & mode_type_mask) == mode_directory;
        if (directory && !target_directory)
        {
            return Status::not_directory("replacement is not a directory");
        }
        if (!directory && target_directory)
        {
            return Status::is_directory("file cannot replace directory");
        }
        if (auto status = fs_->writable(target); !status.ok())
        {
            return status;
        }
        const auto links = r16(target.data() + 26);
        if (!links)
        {
            return fs_->io_status(corrupt());
        }
        if (directory)
        {
            auto empty = fs_->empty_directory(target_number, target);
            if (!empty)
            {
                return empty.status();
            }
            if (!empty.value())
            {
                return Status::not_empty("replacement directory is not empty");
            }
            auto dot = fs_->child(target_number, target, ".");
            if (!dot)
            {
                return dot.status().code() == StatusCode::not_found ? fs_->io_status(corrupt()) : dot.status();
            }
            if (dot.value() != target_number)
            {
                return fs_->io_status(corrupt());
            }
            auto dotdot = fs_->child(target_number, target, "..");
            if (!dotdot)
            {
                return dotdot.status().code() == StatusCode::not_found ? fs_->io_status(corrupt()) : dotdot.status();
            }
            if (dotdot.value() != new_parent.ino_ || links != 2 || r16(to.value().data() + 26) < 3)
            {
                return fs_->io_status(corrupt());
            }
        }
        auto replacement = fs_->node(target_number, new_name, !check || user::is_system_uid(check->to.credentials.uid));
        if (!replacement)
        {
            return replacement.status();
        }
        victim = replacement.value();
    }
    if (directory)
    {
        auto dot = fs_->child(source_number, source.value(), ".");
        if (!dot)
        {
            return dot.status().code() == StatusCode::not_found ? fs_->io_status(corrupt()) : dot.status();
        }
        if (dot.value() != source_number)
        {
            return fs_->io_status(corrupt());
        }
        auto dotdot = fs_->child(source_number, source.value(), "..");
        if (!dotdot)
        {
            return dotdot.status().code() == StatusCode::not_found ? fs_->io_status(corrupt()) : dotdot.status();
        }
        if (dotdot.value() != ino_ || r16(source.value().data() + 26) < 2 || r16(from.value().data() + 26) < 3)
        {
            return fs_->io_status(corrupt());
        }
        if (auto status = fs_->validate_move(source_number, new_parent.ino_); !status.ok())
        {
            return status;
        }
        if (!target_number && r16(to.value().data() + 26) == 65535)
        {
            return Status::link_limit("destination directory link count exceeded");
        }
    }
    if (fs_->maintained() && !fs_->durable() && !target_number)
    {
        auto insertion = fs_->preflight_insert(to.value(), new_name);
        if (!insertion)
        {
            return insertion.status();
        }
    }
    Ext4FileSystem::TimestampEvent event;
    std::array<Ext4FileSystem::TimestampTarget, 4> times{};
    usize time_count = 0;
    times[time_count++] = {&from.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change};
    if (ino_ != new_parent.ino_)
    {
        times[time_count++] = {&to.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change};
    }
    times[time_count++] = {&source.value(), Ext4TimestampFields::change};
    if (victim)
    {
        times[time_count++] = {&target, Ext4TimestampFields::change};
    }
    if (auto status = fs_->prepare_event(event, {times.data(), time_count}); !status)
    {
        return status;
    }
    if (ino_ == new_parent.ino_)
    {
        to.value() = from.value();
    }
    if (auto status = fs_->journal_reserve(credits::rename, credits::insert_allocations + 2); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_);
    if (target_number)
    {
        if (auto status = fs_->replace_entry(
                new_parent.ino_,
                to.value(),
                new_name,
                source_number,
                fs_->metadata(source.value()).type,
                &target_location.value()
            );
            !status.ok())
        {
            return status;
        }
    }
    else if (
        auto status =
            fs_->insert(new_parent.ino_, to.value(), new_name, source_number, fs_->metadata(source.value()).type);
        !status.ok()
    )
    {
        return status;
    }
    // Insertion or inline expansion in the same directory can move the source.
    const auto* known = &source_location.value();
    if (ino_ == new_parent.ino_ && (!target_number || fs_->is_inline(from.value())))
    {
        known = nullptr;
        from = fs_->inode(ino_);
        if (!from)
        {
            return from.status();
        }
    }
    if (auto status =
            fs_->apply_event(event, from.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change);
        !status)
    {
        return status;
    }
    if (auto status = fs_->replace_entry(ino_, from.value(), old_name, 0, NodeType::regular, known); !status.ok())
    {
        return status;
    }
    if (directory)
    {
        if (ino_ != new_parent.ino_)
        {
            if (auto status =
                    fs_->replace_entry(source_number, source.value(), "..", new_parent.ino_, NodeType::directory);
                !status.ok())
            {
                return status;
            }
        }
        w16(from.value().data() + 26, r16(from.value().data() + 26) - 1);
    }
    if (directory || fs_->maintained())
    {
        if (auto status = fs_->save_inode(ino_, from.value()); !status.ok())
        {
            return status;
        }
    }
    if (fs_->maintained())
    {
        // An insertion already saved the destination; replacement must save its
        // planned M/C explicitly. Distinct parents cannot alias this reload.
        if (ino_ != new_parent.ino_ && target_number)
        {
            if (auto status = fs_->save_inode(new_parent.ino_, to.value()); !status)
            {
                return status;
            }
        }
        if (auto status = fs_->save_inode(source_number, source.value()); !status)
        {
            return status;
        }
    }
    change.kind = notify::moved_from;
    change.parent = {fs_, ino_};
    change.name = old_name;
    change.directory = directory;
    change.source = {fs_, source_number};
    change.destination = {fs_, new_parent.ino_};
    change.replacement = new_name;
    if (victim)
    {
        change.victim = {fs_, victim->ino_};
        w16(target.data() + 26, directory ? 0 : r16(target.data() + 26) - 1);
        if (fs_->durable() && !r16(target.data() + 26))
        {
            if (auto status = fs_->orphan_add(victim->ino_, target); !status.ok())
            {
                return status;
            }
        }
        if (auto status = fs_->save_inode(victim->ino_, target); !status.ok())
        {
            return status;
        }
        if (!r16(target.data() + 26))
        {
            fs_->detach(*victim, change);
        }
    }
    mutation.committed = true;
    return true;
}

Status Ext4Node::remove_active(
    std::string_view name,
    bool directory,
    const ResolveContext& context,
    RemovalCheck* check,
    notify::Change& change
)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    if (auto status = name_status(name, "invalid removal name"); !status)
    {
        return status;
    }
    auto parent = fs_->inode(ino_);
    if (!parent)
    {
        return parent.status();
    }
    if (auto status = fs_->writable(parent.value()); !status.ok())
    {
        return status;
    }
    Ext4FileSystem::DirectoryEdit edit;
    auto* plan = fs_->is_inline(parent.value()) ? nullptr : &edit;
    auto location = fs_->find(ino_, parent.value(), name, plan);
    if (!location)
    {
        return location.status();
    }
    const auto number = location.value().inode;
    if (!number || number > fs_->inodes_)
    {
        return fs_->io_status(corrupt());
    }
    auto identity = fs_->node(number, name, user::is_system_uid(context.credentials.uid));
    if (!identity)
    {
        return identity.status();
    }
    auto* victim = identity.value();
    if (check && &check->victim != victim)
    {
        return check->conflict();
    }
    auto data = fs_->inode(victim->ino_);
    if (!data)
    {
        return data.status();
    }
    const auto current = fs_->metadata(data.value());
    if (auto status = entry_access(context, fs_->metadata(parent.value()), &current); !status)
    {
        return status;
    }
    if (auto status = fs_->writable(data.value()); !status.ok())
    {
        return status;
    }
    if (((r16(data.value().data()) & mode_type_mask) == mode_directory) != directory)
    {
        return Status::invalid_argument("removal type mismatch");
    }
    if (directory)
    {
        auto empty = fs_->empty_directory(victim->ino_, data.value());
        if (!empty)
        {
            return empty.status().code() == StatusCode::io_error ? fs_->io_status(empty.status()) : empty.status();
        }
        if (!empty.value())
        {
            return Status::not_empty("directory not empty");
        }
    }
    const auto links = r16(data.value().data() + 26);
    if (!links || (directory && (links != 2 || r16(parent.value().data() + 26) < 3)))
    {
        return fs_->io_status(corrupt());
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget times[]{
        {&parent.value(), Ext4TimestampFields::modification | Ext4TimestampFields::change},
        {&data.value(), Ext4TimestampFields::change}
    };
    if (auto status = fs_->prepare_event(event, times); !status)
    {
        return status;
    }
    if (auto status = fs_->journal_reserve(credits::remove, 1); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_, fs_->maintained());
    if (auto status = fs_->erase_entry(ino_, parent.value(), name, plan); !status)
    {
        return status;
    }
    w16(data.value().data() + 26, directory ? 0 : links - 1);
    if (fs_->durable() && !r16(data.value().data() + 26))
    {
        if (auto status = fs_->orphan_add(victim->ino_, data.value()); !status.ok())
        {
            return status;
        }
    }
    if (auto status = fs_->save_inode(victim->ino_, data.value()); !status.ok())
    {
        return status;
    }
    if (directory)
    {
        w16(parent.value().data() + 26, r16(parent.value().data() + 26) - 1);
    }
    if (directory || fs_->maintained())
    {
        if (auto status = fs_->save_inode(ino_, parent.value()); !status.ok())
        {
            return status;
        }
    }
    change.kind = notify::deleted;
    change.name = name;
    change.parent = {fs_, ino_};
    change.victim = {fs_, victim->ino_};
    change.directory = directory;
    if (!r16(data.value().data() + 26))
    {
        fs_->detach(*victim, change);
    }
    mutation.committed = true;
    return Status::success();
}

Status Ext4FileSystem::apply_mode(u32 ino, Inode& record, u32 mode)
{
    TimestampEvent event;
    const TimestampTarget target{&record, Ext4TimestampFields::change};
    if (auto status = prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }
    if (auto status = journal_reserve(1); !status)
    {
        return status;
    }
    NamespaceMutation mutation(*this, maintained());
    w16(record.data(), static_cast<u16>((r16(record.data()) & mode_type_mask) | (mode & mode_permission_mask)));
    if (auto status = save_inode(ino, record); !status)
    {
        return status;
    }
    mutation.committed = true;
    return Status::success();
}

Status Ext4Node::chmod_active(u32 mode)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    if (fs_->maintained())
    {
        if (auto status = fs_->writable(data.value()); !status)
        {
            return status;
        }
    }
    return fs_->apply_mode(ino_, data.value(), mode);
}

ModeChangeResult Ext4Node::change_mode_active(u32 mode, user::Credentials caller)
{
    if (!fs_ || !ino_)
    {
        return ModeChangeResult::failure(Status::not_found("ext4 node was removed"));
    }
    if (!fs_->writable_)
    {
        return ModeChangeResult::read_only();
    }
    if (!fs_->maintained())
    {
        return ModeChangeResult::unavailable();
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status().code() == StatusCode::unsupported ? ModeChangeResult::unavailable()
                                                               : ModeChangeResult::failure(data.status());
    }
    const auto type = r16(data.value().data()) & mode_type_mask;
    if (type != mode_regular && type != mode_directory && type != mode_socket && type != mode_fifo)
    {
        return ModeChangeResult::unavailable();
    }
    if (auto status = fs_->writable(data.value()); !status)
    {
        return status.code() == StatusCode::unsupported ? ModeChangeResult::unavailable()
                                                        : ModeChangeResult::failure(status);
    }
    const auto metadata = fs_->metadata(data.value());
    const auto decision = mode_change_policy(metadata.uid, metadata.gid, mode, caller);
    if (!decision.authorized)
    {
        return ModeChangeResult::failure(Status::permission("only root or the inode owner can change mode"));
    }
    // The admitted boot-CPU context is serialized. Authority and ctime staging
    // use this one inode record; this is not a concurrent inode-lock guarantee.
    auto status = fs_->apply_mode(ino_, data.value(), decision.permissions);
    return status.code() == StatusCode::unsupported ? ModeChangeResult::unavailable()
                                                    : ModeChangeResult::failure(status);
}

Status Ext4Node::chown_active(u32 uid, u32 gid, bool clear_set_id)
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    if (fs_->maintained())
    {
        if (auto status = fs_->writable(data.value()); !status)
        {
            return status;
        }
    }
    Ext4FileSystem::TimestampEvent event;
    const Ext4FileSystem::TimestampTarget target{&data.value(), Ext4TimestampFields::change};
    if (auto status = fs_->prepare_event(event, {&target, 1}); !status)
    {
        return status;
    }
    if (auto status = fs_->journal_reserve(1); !status)
    {
        return status;
    }
    Ext4FileSystem::NamespaceMutation mutation(*fs_, fs_->maintained());
    w16(data.value().data() + 2, static_cast<u16>(uid));
    w16(data.value().data() + 24, static_cast<u16>(gid));
    w16(data.value().data() + 120, static_cast<u16>(uid >> 16));
    w16(data.value().data() + 122, static_cast<u16>(gid >> 16));
    if (const u16 mode = r16(data.value().data()); clear_set_id && (mode & mode_type_mask) == mode_regular)
    {
        u16 cleared = static_cast<u16>(mode & ~04000u);
        if (mode & 010u)
        {
            cleared = static_cast<u16>(cleared & ~02000u);
        }
        w16(data.value().data(), cleared);
    }
    if (auto status = fs_->save_inode(ino_, data.value()); !status)
    {
        return status;
    }
    mutation.committed = true;
    return Status::success();
}

Result<DirectoryListing> Ext4Node::list_active(DirectoryReadIntent intent, usize start, bool paged) const
{
    if (!fs_ || !ino_)
    {
        return Status::not_found("ext4 node was removed");
    }
    auto data = fs_->inode(ino_);
    if (!data)
    {
        return data.status();
    }
    if ((r16(data.value().data()) & mode_type_mask) != mode_directory)
    {
        return Status::invalid_argument("not a directory");
    }
    // Filled in the caller's result (one page on the stack, not two).
    Result<DirectoryListing> listing{std::in_place};
    auto& out = listing.value();
    const auto size = fs_->directory_size(data.value());
    if (!size || size % fs_->block_size_)
    {
        return fs_->io_status(corrupt());
    }
    const auto saved = fs_->listing_;
    const usize requested = start;
    const bool resume = paged && start && saved.ino == ino_ && saved.next == start;
    if (resume)
    {
        start = 0;
    }
    for (u32 logical = resume ? saved.logical : 0; logical < size / fs_->block_size_; ++logical)
    {
        Ext4FileSystem::Block buffer{};
        auto info = fs_->directory_block(ino_, data.value(), logical, buffer);
        if (!info)
        {
            return info.status().code() == StatusCode::io_error ? fs_->io_status(info.status()) : info.status();
        }
        if (info.value().skip)
        {
            continue;
        }
        Status failure{};
        bool full = false;
        const usize from = resume && logical == saved.logical ? saved.offset : 0;
        if (from > info.value().end)
        {
            return fs_->io_status(corrupt());
        }
        if (!ext4_detail::walk_dirents(
                buffer.data() + from,
                info.value().end - from,
                [&](const ext4_detail::Dirent& entry)
                {
                    OK_PATH_COUNT(dirents);
                    const auto number = entry.inode;
                    const auto name = entry.name;
                    if (!number || name == "." || name == "..")
                    {
                        return true;
                    }
                    if (start)
                    {
                        --start;
                        return true;
                    }
                    if (out.count == out.entries.size())
                    {
                        if (paged)
                        {
                            fs_->listing_ = {ino_, logical, from + entry.offset, requested + out.count};
                        }
                        full = true;
                        return false;
                    }
                    FileAttributes times;
                    auto child_inode = fs_->inode(number, &times);
                    if (!child_inode)
                    {
                        failure = child_inode.status();
                        return false;
                    }
                    auto& target = out.entries[out.count++];
                    if (auto status = target.name.assign(name); !status.ok())
                    {
                        failure = status;
                        return false;
                    }
                    target.metadata = fs_->metadata(child_inode.value());
                    if (fs_->maintained())
                    {
                        target.metadata.attributes = times;
                        target.metadata.attributes.access.source = target.metadata.attributes.modification.source =
                            target.metadata.attributes.change.source = TimestampSource::maintained_ext4;
                    }
                    target.metadata.attributes.inode = number;
                    target.metadata.attributes.mark(Attribute::inode);
                    return true;
                }
            ))
        {
            return fs_->io_status(corrupt());
        }
        if (!failure)
        {
            return failure;
        }
        if (full)
        {
            if (paged)
            {
                return listing;
            }
            return Status::overflow("directory listing capacity exceeded");
        }
    }
    if (intent == DirectoryReadIntent::access)
    {
        if (auto status = fs_->access_event(ino_, data.value()); !status)
        {
            return status;
        }
    }
    return listing;
}
} // namespace ok::fs
