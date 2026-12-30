#include "ok/fs/vfs.hpp"

#include "inotify.hpp"
#include "lookup_caller.hpp"
#include "mapped_file.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/core/lowest_bit.hpp"
#include "ok/fs/archive_directory_profile.hpp"
#include "ok/fs/mode_policy.hpp"
#include "ok/smp/kernel_work.hpp"
#include "path_metrics.hpp"
#include "ram_directory.hpp"
#include "ram_lookup_stats.hpp"

#include <utility>

namespace ok::fs
{
notify::Finish notify::order_mounted(const MountedChange& change)
{
    using Kind = MountedChange::Kind;
    if (change.opener)
    {
        track(*change.opener);
    }
    if ((change.kind == Kind::create || change.kind == Kind::retire) && !watches.load(std::memory_order_acquire))
    {
        return nullptr;
    }
    lock.lock();
    return [](const MountedChange* entry)
    {
        Change pending;
        if (entry && entry->kind == Kind::retire)
        {
            pending.batch.emit(entry->victim, delete_self);
        }
        else if (entry)
        {
            pending.kind = entry->kind == Kind::move ? moved_from : entry->kind == Kind::create ? created : deleted;
            pending.parent = entry->parent;
            pending.name = entry->name;
            pending.directory = entry->directory;
            pending.source = entry->source;
            pending.destination = entry->destination;
            pending.replacement = entry->replacement;
            pending.victim = entry->victim;
            pending.commit_locked();
        }
        lock.unlock();
    };
}

namespace
{
// An index carries no identity, even when another VFS updates it.
constinit std::atomic<usize> ram_reuse_hint{};

Status preserve_operation(Status operation, Status cleanup)
{
    return operation.ok() ? cleanup : operation;
}

template <typename T>
Result<T> preserve_operation(Result<T> operation, Status cleanup)
{
    if (!operation)
    {
        return operation.status();
    }
    if (!cleanup)
    {
        return cleanup;
    }
    return operation;
}

Status operation_status(Status operation)
{
    return operation;
}

template <typename T>
Status operation_status(const Result<T>& operation)
{
    return operation.status();
}

template <typename Resolved, typename Operation>
auto with_retained(Resolved& resolved, Operation&& operation)
{
    auto result = std::forward<Operation>(operation)();
    auto cleanup = resolved.retained->release();
    if constexpr (std::same_as<decltype(result), Status>)
    {
        return preserve_operation(result, cleanup);
    }
    if (auto status = preserve_operation(operation_status(result), cleanup); !status)
    {
        return decltype(result)(status);
    }
    return result;
}

template <typename Operation>
auto with_reference(PathReference& reference, Operation&& operation)
{
    auto result = std::forward<Operation>(operation)();
    auto cleanup = reference.release();
    if constexpr (std::same_as<decltype(result), Status>)
    {
        return preserve_operation(result, cleanup);
    }
    if (auto status = preserve_operation(operation_status(result), cleanup); !status)
    {
        return decltype(result)(status);
    }
    return result;
}

Status transfer_retained(std::optional<PathReference>& current, PathReference incoming)
{
    auto status = current ? current->release() : Status{};
    if (!status)
    {
        static_cast<void>(incoming.release());
        return status;
    }
    current.emplace(std::move(incoming));
    return {};
}
} // namespace

Status require_access(const Metadata& metadata, Credentials credentials, u32 access)
{
    return has_access(metadata, credentials, access) ? Status::success()
                                                     : Status::denied("filesystem permission denied");
}

SocketPathReference::~SocketPathReference()
{
    static_cast<void>(release());
}

Status SocketPathReference::release()
{
    auto* owner = std::exchange(owner_, nullptr);
    const auto handle = std::exchange(handle_, PathHandle{});
    return owner ? owner->release_socket_reference(handle) : Status::success();
}

Status RamNode::configure(std::string_view name, NodeType type, FileBuffer* data)
{
    RamDirectoryIndex::Retirement retired;
    smp::ScopedSpinLock guard(lock_);
    if (borrowed_identity_exposed_ || references_ || (used_ && metadata_.link_count))
    {
        return Status::busy("RAM node identity remains linked, exposed or held");
    }
    if (metadata_.type == NodeType::directory)
    {
        retired.invalidate(*this);
        index_threshold_ = initial_index_threshold;
    }
    return configure_locked(name, type, data);
}

Status RamNode::configure_locked(std::string_view name, NodeType type, FileBuffer* data)
{
    if (name != name_.view())
    {
        if (owner_ && entry_.node && entry_.name.empty())
        {
            return Status::busy("cannot replace a published RAM name");
        }
        if (auto status = name_.assign(name); !status.ok())
        {
            return status;
        }
    }
    metadata_ = Metadata{
        .type = type,
        .size = 0,
        .mode = mode_for(type, type == NodeType::directory ? 0755u : 0644u),
        .uid = default_uid,
        .gid = default_gid,
        .link_count = type == NodeType::directory ? 2u : 1u,
        .block_size = metadata_block_size,
        .blocks = 0,
    };
    used_ = true;
    data_ = data;
    readonly_ = false;
    readonly_data_ = {};
    if (data_ != nullptr)
    {
        OK_PATH_COUNT(clears);
        *data_ = {};
    }
    child_count_ = 0;
    references_ = 0;
    parent_ = nullptr;
    first_child_ = last_child_ = cursor_ = nullptr;
    metadata_.attributes.access = metadata_.attributes.modification = metadata_.attributes.change = now();
    return Status::success();
}

EpochTimestamp RamNode::now() const
{
    EpochTimestamp time{};
    const auto clock = owner_ ? owner_->ram_clock_.load(std::memory_order_acquire) : nullptr;
    if (!clock || !clock(time))
    {
        time = {};
    }
    time.source = TimestampSource::maintained_ram;
    return time;
}

void RamNode::changed_locked(bool contents)
{
    const auto time = now();
    metadata_.attributes.change = time;
    if (contents)
    {
        metadata_.attributes.modification = time;
    }
}

Status RamNode::set_times(TimestampChange access, TimestampChange modification)
{
    using Kind = TimestampChange::Kind;
    for (const auto& change : {access, modification})
    {
        if (change.kind == Kind::value && change.nanoseconds >= 1000000000u)
        {
            return Status::invalid_argument("timestamp nanoseconds out of range");
        }
    }
    smp::ScopedSpinLock guard(lock_);
    if (!used_ || (!metadata_.link_count && !references_))
    {
        return Status::not_found("RAM node is unlinked and closed");
    }
    const auto time = now();
    const auto apply = [&](EpochTimestamp& field, const TimestampChange& change)
    {
        if (change.kind == Kind::now)
        {
            field = time;
        }
        else if (change.kind == Kind::value)
        {
            field = {change.seconds, change.nanoseconds, TimestampSource::maintained_ram};
        }
    };
    apply(metadata_.attributes.access, access);
    apply(metadata_.attributes.modification, modification);
    metadata_.attributes.change = time;
    times_set_.fetch_add(1, std::memory_order_release);
    return Status::success();
}

Status RamNode::configure_readonly(std::string_view name, std::span<const std::byte> data, u32 mode)
{
    smp::ScopedSpinLock guard(lock_);
    if (used_ && (backing_ || references_ || metadata_.type != NodeType::regular || metadata_.link_count != 1))
    {
        return Status::busy("RAM readonly replacement requires an unshared closed live file");
    }
    // Replacing this live file's backing preserves its published inode identity.
    // Reinitializing an unlinked exposed slot is forbidden by the guard above.
    const auto attributes = metadata_.attributes;
    if (auto status = configure_locked(name, NodeType::regular, nullptr); !status.ok())
    {
        return status;
    }
    metadata_.attributes = attributes;
    readonly_ = true;
    readonly_data_ = data;
    metadata_.size = data.size();
    metadata_.mode = mode_for(NodeType::regular, mode);
    return Status::success();
}

namespace
{
bool valid_component(std::string_view name)
{
    return !name.empty() && name != "." && name != ".." && name.size() < name_capacity
           && name.find('/') == std::string_view::npos && name.find('\0') == std::string_view::npos;
}

bool names_parent(FinalComponent policy)
{
    return policy == FinalComponent::parent || policy == FinalComponent::unlink_parent
           || policy == FinalComponent::rmdir_parent || policy == FinalComponent::rename_parent;
}

// Linux's answers for a path that ends in the root, "." or "..": the name
// exists, and nothing can take it away.
Status special_name(FinalComponent policy, std::string_view name)
{
    switch (policy)
    {
        case FinalComponent::unlink_parent:
            return Status::is_directory("unlink of a directory");
        case FinalComponent::rmdir_parent:
            return name == "."    ? Status::invalid_argument("rmdir of the current directory")
                   : name == ".." ? Status::not_empty("rmdir of a parent directory")
                                  : Status::busy("rmdir of the root");
        case FinalComponent::rename_parent:
            return Status::busy("rename of a special name");
        default:
            return Status::already_exists("the name is a directory");
    }
}

Status ram_component(std::string_view name, const char* invalid)
{
    if (name.size() >= max_path_segment)
    {
        return Status::name_too_long("RAM name exceeds 255 bytes");
    }
    return valid_component(name) ? Status{} : Status::invalid_argument(invalid);
}
} // namespace

namespace
{
template <typename Operation>
Status retry_name(Operation attempt)
{
    for (usize i = 0; i < 4; ++i)
    {
        bool changed = false;
        const auto status = attempt(changed);
        if (!status || !changed)
        {
            return status;
        }
    }
    // Exclude other commits from the next lookup through the change.
    if (auto status = name_gate.enter_exclusive(); !status)
    {
        return status;
    }
    bool changed = false;
    const auto status = attempt(changed);
    name_gate.leave_exclusive();
    return status && changed ? Status::fault("name changed under exclusive gate") : status;
}

// The owning VFS's ram_topology lock for a scope (spec 4.13): taken before
// any RAM node lock for entry changes and locked lookup. A node no VFS
// configured (a hosted fixture's) has none.
class TopologyGuard final
{
public:
    explicit TopologyGuard(
        smp::RankedSpinLock<smp::LockRank::ram_topology>* lock,
        notify::Change* change = nullptr
    ) noexcept
        : lock_(lock)
        , change_(change)
    {
        if (lock_)
        {
            lock_->lock();
        }
    }

    ~TopologyGuard()
    {
        // The node locks have gone. A later rename still cannot pass us.
        if (change_)
        {
            change_->commit();
        }
        if (lock_)
        {
            lock_->unlock();
        }
    }

    TopologyGuard(const TopologyGuard&) = delete;
    TopologyGuard& operator=(const TopologyGuard&) = delete;

private:
    smp::RankedSpinLock<smp::LockRank::ram_topology>* lock_;
    notify::Change* change_;
};
} // namespace

// The retained parent outlives this one operation. Never dereference an old
// list position until the parent lock confirms there has been no edit.
struct RamNameProbe
{
    RamNode* directory{};
    u64 revision{};
    RamNode::Child* entry{};
};

RamNode::Child*& RamNode::bucket(std::string_view name) const
{
    u32 hash = pool_index_;
    for (unsigned char c : name)
    {
        hash = (hash ^ c) * 16777619u;
    }
    return owner_->names_[hash % owner_->names_.size()];
}

void RamNode::index_child(Child& entry)
{
    cursor_ = nullptr;
    ++revision_;
    if (owner_)
    {
        entry.directory = this;
        entry.collision = std::exchange(bucket(entry.label()), &entry);
    }
}

void RamNode::unindex_child(Child& entry)
{
    cursor_ = nullptr;
    ++revision_;
    if (owner_)
    {
        auto** link = &bucket(entry.label());
        while (*link != &entry)
        {
            link = &(*link)->collision;
        }
        *link = entry.collision;
    }
}

RamNode::Child* RamNode::child_entry(std::string_view name, const RamNameProbe* probe) const
{
    if (probe && probe->directory == this && probe->revision == revision_)
    {
        return probe->entry;
    }
    OK_PATH_COUNT(ram_probes);
    const bool hashed = owner_ && child_count_ > 8;
    for (auto* entry = hashed ? bucket(name) : first_child_; entry; entry = hashed ? entry->collision : entry->next)
    {
        OK_PATH_COUNT(ram_candidates);
        if ((!hashed || entry->directory == this) && entry->label() == name)
        {
            return entry;
        }
    }
    return nullptr;
}

RamNode::Child* RamNode::free_entry(RamNode& child)
{
    if (!child.entry_.node)
    {
        return &child.entry_;
    }
    if (owner_)
    {
        for (auto& entry : owner_->link_entries_)
        {
            if (!entry.node)
            {
                return &entry;
            }
        }
    }
    return nullptr;
}

void RamNode::append_child(Child& entry, std::string_view name, RamNode& child)
{
    // The primary name is immutable while the node is held.
    if (owner_ && name.data() == child.name().data() && name.size() == child.name().size())
    {
        entry.name.clear();
    }
    else
    {
        OK_PATH_COUNT(entry_copies);
        static_cast<void>(entry.name.assign(name));
    }
    entry.node = &child;
    entry.next = nullptr;
    entry.previous = last_child_;
    index_child(entry);
    (last_child_ ? last_child_->next : first_child_) = &entry;
    last_child_ = &entry;
    ++child_count_;
}

void RamNode::unlink_child(Child& entry)
{
    unindex_child(entry);
    (entry.previous ? entry.previous->next : first_child_) = entry.next;
    if (entry.next)
    {
        entry.next->previous = entry.previous;
    }
    else
    {
        last_child_ = entry.previous;
    }
    entry.node = nullptr;
    --child_count_;
}

bool RamNode::reusable() const
{
    smp::ScopedSpinLock guard(lock_);
    return !borrowed_identity_exposed_ && (!used_ || (metadata_.link_count == 0 && references_ == 0));
}

void RamNode::discard()
{
    smp::ScopedSpinLock guard(lock_);
    metadata_.link_count = 0;
}

Status RamNode::retain()
{
    smp::ScopedSpinLock guard(lock_);
    return retain_locked();
}

Status RamNode::retain_locked()
{
    OK_PATH_COUNT(ram_retains);
    if (!used_ || (!metadata_.link_count && !references_))
    {
        return Status::not_found("RAM node is unlinked and closed");
    }
    if (references_ == ~u32{0})
    {
        return Status::overflow("RAM node reference count exceeded");
    }
    ++references_;
    return Status::success();
}

Status RamNode::release()
{
    OK_PATH_COUNT(ram_releases);
    std::optional<notify::Key> dead;
    user::native::SharedFileHandle handle{};
    const auto* owner = owner_;
    void* page{};
    {
        smp::ScopedSpinLock guard(lock_);
        if (!references_)
        {
            return Status::invalid_argument("RAM node reference count is zero");
        }
        --references_;
        if (references_ || metadata_.link_count)
        {
            return {};
        }
        if (notify::watches.load(std::memory_order_acquire))
        {
            dead = notify::identify(*this, metadata_);
        }
        if (owner && !borrowed_identity_exposed_)
        {
            ram_reuse_hint.store(pool_index_, std::memory_order_relaxed);
        }
        handle = take_backing_locked(page);
    }
    if (dead)
    {
        notify::Batch batch;
        const notify::Lock::Guard hold(notify::lock);
        batch.emit(*dead, notify::delete_self);
    }
    if (page)
    {
        owner->storage_.return_page(*owner->storage_.owner, page);
    }
    return handle ? owner->storage_.release(*owner->storage_.owner, handle) : Status{};
}

user::native::SharedFileHandle RamNode::backing() const
{
    smp::ScopedSpinLock guard(lock_);
    return backing_;
}

user::native::SharedFileHandle RamNode::backing(u32& times) const
{
    smp::ScopedSpinLock guard(lock_);
    times = times_set_.load(std::memory_order_relaxed);
    return backing_;
}

void RamNode::stored(u32 times)
{
    smp::ScopedSpinLock guard(lock_);
    OK_PATH_COUNT(read_locks);
    changed_locked(times == times_set_.load(std::memory_order_relaxed));
}

user::native::SharedFileHandle RamNode::take_backing_locked(void*& link_page)
{
    if (references_ || metadata_.link_count)
    {
        return {};
    }
    link_page = take_link_locked();
    return std::exchange(backing_, {});
}

namespace
{
// Unlink and replacement commit under the node locks. Retire only after unlocking.
struct UnlinkedFile
{
    const user::native::ShmStorage* storage;
    user::native::SharedFileHandle handle{};

    void* page{};

    ~UnlinkedFile()
    {
        if (page)
        {
            storage->return_page(*storage->owner, page);
        }
        if (handle)
        {
            static_cast<void>(storage->release(*storage->owner, handle));
        }
    }
};
} // namespace

Status RamNode::expose_borrowed_identity()
{
    smp::ScopedSpinLock guard(lock_);
    if (!used_)
    {
        return Status::not_found("RAM node identity is unavailable");
    }
    borrowed_identity_exposed_ = true;
    return {};
}

Status RamNode::attach_child(RamNode& child, std::string_view name, const ResolveContext& context)
{
    RamDirectoryIndex::Retirement retired;
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr, &change);
    smp::ScopedSpinLock guard(lock_);
    if (metadata_.type != NodeType::directory)
    {
        return Status::not_directory("parent is not a directory");
    }
    if (auto status = entry_access(context, metadata_); !status)
    {
        return status;
    }
    if (name.empty())
    {
        name = child.name();
    }
    if (&child == this)
    {
        return Status::invalid_argument("invalid directory entry");
    }
    if (auto status = ram_component(name, "invalid directory entry"); !status)
    {
        return status;
    }
    if (child_entry(name, context.probe))
    {
        return Status::already_exists("directory entry exists");
    }
    auto* entry = free_entry(child);
    if (!entry)
    {
        return Status::no_space("RAM hard link entry pool exhausted");
    }
    retired.invalidate(*this);
    append_child(*entry, name, child);
    changed_locked(true);
    if (child.metadata_.type == NodeType::directory)
    {
        ++metadata_.link_count;
        child.parent_ = this;
    }
    if (notify::watches.load(std::memory_order_acquire))
    {
        change.kind = notify::created;
        change.parent = notify::identify(*this, metadata_);
        change.name = name;
        change.directory = child.metadata_.type == NodeType::directory;
    }
    if (context.alias)
    {
        if (context.defer_alias)
        {
            context.alias->parent = {owner_, metadata_.attributes.inode};
            context.alias->original = &child;
        }
        else
        {
            context.alias->self = notify::identify(child, child.metadata_);
        }
        change.opener = context.alias;
    }
    return Status::success();
}

Result<bool> RamNode::detach_child(std::string_view name, const Node& expected, const ResolveContext& context)
{
    UnlinkedFile removed{owner_ ? &owner_->storage_ : nullptr};
    RamDirectoryIndex::Retirement retired;
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr, &change);
    smp::ScopedSpinLock guard(lock_);
    if (metadata_.type != NodeType::directory)
    {
        return Status::not_directory("parent is not a directory");
    }
    auto* entry = child_entry(name, context.probe);
    if (!entry || entry->node != &expected)
    {
        return false;
    }
    auto& child = *entry->node;
    {
        smp::ScopedSpinLock child_guard(child.lock_);
        if (auto status = entry_access(context, metadata_, &child.metadata_); !status)
        {
            return status;
        }
        if (child.metadata_.type == NodeType::directory && child.child_count_)
        {
            return Status::not_empty("directory is not empty");
        }
        retired.invalidate(*this);
        if (child.metadata_.type == NodeType::directory)
        {
            --metadata_.link_count;
            child.metadata_.link_count = 0;
            child.parent_ = nullptr;
        }
        else
        {
            --child.metadata_.link_count;
        }
        unlink_child(*entry);
        changed_locked(true);
        child.changed_locked(false);
        // The checked removal holds one reference. Any opening or parked
        // alias would still hold another while the child lock is held.
        if (context.probe && child.references_ == 1 && !notify::watches.load(std::memory_order_acquire))
        {
            return true;
        }
        change.kind = notify::deleted;
        change.parent = notify::identify(*this, metadata_);
        change.name = name;
        change.directory = child.metadata_.type == NodeType::directory;
        change.victim = notify::identify(child, child.metadata_);
        change.dead = !child.metadata_.link_count && !child.references_;
        removed.handle = child.take_backing_locked(removed.page);
        return true;
    }
}

Status RamNode::link(std::string_view name, Node& target)
{
    return link_checked(name, target, {});
}

Status RamNode::link_checked(std::string_view name, Node& target, const ResolveContext& context)
{
    auto* node = owner_ ? owner_->ram_node(&target) : nullptr;
    if (!node)
    {
        return Status::cross_device("hard link crosses filesystems");
    }
    auto& inode = *node;
    if (&inode == this || inode.type() == NodeType::directory)
    {
        return Status::permission("directories cannot be hard linked");
    }
    if (auto status = ram_component(name, "invalid hard link name"); !status)
    {
        return status;
    }
    RamDirectoryIndex::Retirement retired;
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr, &change);
    smp::ScopedSpinLock guard(lock_);
    smp::ScopedSpinLock inode_guard(inode.lock_);
    if (metadata_.type != NodeType::directory)
    {
        return Status::not_directory("destination is not a directory");
    }
    if (!metadata_.link_count || !inode.metadata_.link_count)
    {
        return Status::not_found("hard link references an unlinked node");
    }
    if (auto status = entry_access(context, metadata_); !status)
    {
        return status;
    }
    if (child_entry(name, context.probe))
    {
        return Status::already_exists("hard link name exists");
    }
    if (inode.metadata_.link_count == ~u32{0})
    {
        return Status::link_limit("RAM link count exceeded");
    }
    auto* entry = free_entry(inode);
    if (!entry)
    {
        return Status::no_space("RAM hard link entry pool exhausted");
    }
    retired.invalidate(*this);
    append_child(*entry, name, inode);
    ++inode.metadata_.link_count;
    changed_locked(true);
    inode.changed_locked(false);
    if (notify::watches.load(std::memory_order_acquire))
    {
        change.kind = notify::created;
        change.parent = notify::identify(*this, metadata_);
        change.name = name;
        change.source = notify::identify(inode, inode.metadata_);
    }
    return Status::success();
}

Result<bool> RamNode::move_child(
    std::string_view old_name,
    const Node& expected,
    RamNode& new_parent,
    std::string_view new_name,
    const Node* expected_target,
    const ResolveContext& from,
    const ResolveContext& to
)
{
    if (!owner_ || new_parent.owner_ != owner_)
    {
        return Status::cross_device("rename crosses filesystems");
    }
    if (auto status = ram_component(old_name, "invalid rename component"); !status)
    {
        return status;
    }
    if (auto status = ram_component(new_name, "invalid rename component"); !status)
    {
        return status;
    }
    UnlinkedFile removed{&owner_->storage_};
    RamDirectoryIndex::Retirement retired;
    RamDirectoryIndex::Retirement replaced;
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    // One ram_topology hold makes the rename atomic against every locked
    // lookup and entry change of this filesystem. An index is withdrawn
    // before the entries change, and both directory locks stay held through
    // invalidation and the whole move.
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr, &change);
    RamNode* first = reinterpret_cast<uptr>(this) < reinterpret_cast<uptr>(&new_parent) ? this : &new_parent;
    RamNode* second = first == this ? &new_parent : this;
    first->lock_.lock();
    if (second != first)
    {
        second->lock_.lock();
    }

    struct Unlock
    {
        RamNode *first, *second;

        ~Unlock()
        {
            if (first != second)
            {
                second->lock_.unlock();
            }
            first->lock_.unlock();
        }
    } unlock{first, second};

    if (metadata_.type != NodeType::directory || new_parent.metadata_.type != NodeType::directory)
    {
        return Status::not_directory("rename parent is not a directory");
    }
    if (!metadata_.link_count || !new_parent.metadata_.link_count)
    {
        return Status::not_found("rename parent was removed");
    }
    auto* source_entry = child_entry(old_name, from.probe);
    auto* source = source_entry ? source_entry->node : nullptr;
    auto* target_entry = new_parent.child_entry(new_name, to.probe);
    auto* target = target_entry ? target_entry->node : nullptr;
    if (source != &expected || target != expected_target)
    {
        return false;
    }
    // A directory being moved can itself be one of the locked parents.
    std::optional<smp::ScopedSpinLock> source_guard, target_guard;
    if (source != this && source != &new_parent)
    {
        source_guard.emplace(source->lock_);
    }
    if (target && target != source && target != this && target != &new_parent)
    {
        target_guard.emplace(target->lock_);
    }
    if (auto status = entry_access(from, metadata_, &source->metadata_); !status)
    {
        return status;
    }
    if (auto status = entry_access(to, new_parent.metadata_, target ? &target->metadata_ : nullptr); !status)
    {
        return status;
    }
    if (source == target)
    {
        return true; // POSIX leaves both names when they name one inode.
    }
    const bool directory = source->type() == NodeType::directory;
    if (directory)
    {
        for (auto* ancestor = &new_parent; ancestor; ancestor = ancestor->parent_)
        {
            if (ancestor == source)
            {
                return Status::invalid_argument("cannot move a directory into its descendant");
            }
        }
    }
    if (target)
    {
        if (directory && target->type() != NodeType::directory)
        {
            return Status::not_directory("directory replacement target is not a directory");
        }
        if (!directory && target->type() == NodeType::directory)
        {
            return Status::is_directory("file cannot replace a directory");
        }
        if (directory && target->child_count_)
        {
            return Status::not_empty("replacement directory is not empty");
        }
    }
    retired.invalidate(*this);
    if (&new_parent != this)
    {
        replaced.invalidate(new_parent);
    }
    if (target)
    {
        if (directory)
        {
            target->metadata_.link_count = 0;
            target->parent_ = nullptr;
            --new_parent.metadata_.link_count;
        }
        else
        {
            --target->metadata_.link_count;
        }
        new_parent.unlink_child(*target_entry);
        target->changed_locked(false);
        removed.handle = target->take_backing_locked(removed.page);
    }
    if (&new_parent == this)
    {
        unindex_child(*source_entry);
        OK_PATH_COUNT(entry_copies);
        static_cast<void>(source_entry->name.assign(new_name));
        index_child(*source_entry);
    }
    else
    {
        // The entry itself moves, so a rename never needs a free one.
        unlink_child(*source_entry);
        new_parent.append_child(*source_entry, new_name, *source);
        if (directory)
        {
            --metadata_.link_count;
            ++new_parent.metadata_.link_count;
            source->parent_ = &new_parent;
        }
        new_parent.changed_locked(true);
    }
    source->changed_locked(false);
    changed_locked(true);
    if (from.probe && to.probe && source->references_ == 1 && (!target || target->references_ == 1)
        && !notify::watches.load(std::memory_order_acquire))
    {
        return true;
    }
    change.kind = notify::moved_from;
    change.parent = notify::identify(*this, metadata_);
    change.name = old_name;
    change.directory = directory;
    change.source = notify::identify(*source, source->metadata_);
    change.destination = notify::identify(new_parent, new_parent.metadata_);
    change.replacement = new_name;
    if (target)
    {
        change.victim = notify::identify(*target, target->metadata_);
        change.dead = !target->metadata_.link_count && !target->references_;
    }
    return true;
}

Result<bool> RamNode::rename_checked(
    std::string_view old_name,
    Node& destination,
    std::string_view new_name,
    const RenameCheck& check
)
{
    auto* parent = owner_ ? owner_->ram_node(&destination) : nullptr;
    if (!parent)
    {
        return Status::cross_device("rename crosses filesystems");
    }
    return move_child(old_name, check.source, *parent, new_name, check.target, check.from, check.to);
}

Status RamNode::rename(std::string_view old_name, Node& destination, std::string_view new_name)
{
    auto* parent = owner_ ? owner_->ram_node(&destination) : nullptr;
    if (!parent)
    {
        return Status::cross_device("rename crosses filesystems");
    }
    return retry_name(
        [&](bool& changed) -> Status
        {
            auto source = lookup_retained<true>(old_name);
            if (!source)
            {
                return source.status();
            }
            auto target = parent->lookup_retained<true>(new_name);
            Result<bool> moved{target.status()};
            if (target || target.status().code() == StatusCode::not_found)
            {
                moved = move_child(old_name, *source.value(), *parent, new_name, target ? target.value() : nullptr);
            }
            const auto target_cleanup = target ? target.value()->release() : Status::success();
            const auto cleanup = preserve_operation(target_cleanup, source.value()->release());
            changed = moved && !moved.value();
            return preserve_operation(moved.status(), cleanup);
        }
    );
}

Metadata RamNode::metadata() const
{
    OK_PATH_COUNT(ram_metadata);
    Metadata out{};
    user::native::SharedFileHandle handle{};
    {
        smp::ScopedSpinLock guard(lock_);
        out = metadata_;
        out.provider.type = ProviderType::ramfs;
        out.blocks = blocks_for_size(out.size);
        for (const auto field :
             {Attribute::blocks512, Attribute::access_time, Attribute::modification_time, Attribute::change_time})
        {
            out.attributes.mark(field);
        }
        handle = backing_;
    }
    if (handle)
    {
        const auto& storage = owner_->storage_;
        const auto extent = storage.extent(*storage.owner, handle);
        out.size = extent.size;
        out.blocks = extent.pages * (max_file_data / 512);
        out.block_size = max_file_data;
    }
    return out;
}

void* RamNode::take_link_locked()
{
    if (metadata_.type != NodeType::symlink)
    {
        return nullptr;
    }
    while (link_)
    {
        auto* chunk = link_;
        link_ = chunk->next;
        chunk->busy.clear(std::memory_order_release);
    }
    // Only a page-backed link owns the bytes of its read-only span.
    metadata_.size = 0;
    return const_cast<std::byte*>(std::exchange(readonly_data_, {}).data());
}

// The creator holds the only reference until the directory entry is published.
Status RamNode::store_link(std::string_view target)
{
    const auto& storage = owner_->storage_;
    if (storage.owner)
    {
        auto* page = static_cast<std::byte*>(storage.take_page(*storage.owner));
        if (!page)
        {
            return Status::no_space("RAM symlink page unavailable");
        }
        bulk::copy(page, target.data(), target.size());
        smp::ScopedSpinLock guard(lock_);
        readonly_ = true;
        readonly_data_ = {page, target.size()};
        metadata_.size = target.size();
        return {};
    }
    smp::ScopedSpinLock guard(lock_);
    auto** tail = &link_;
    for (auto& chunk : owner_->link_chunks_)
    {
        if (chunk.busy.test_and_set(std::memory_order_acquire))
        {
            continue;
        }
        *tail = &chunk;
        chunk.next = nullptr;
        tail = &chunk.next;
        const auto count = target.size() < chunk.bytes.size() ? target.size() : chunk.bytes.size();
        bulk::copy(chunk.bytes.data(), target.data(), count);
        metadata_.size += count;
        target.remove_prefix(count);
        if (target.empty())
        {
            return {};
        }
    }
    return Status::no_space("standalone RAM symlink storage exhausted");
}

usize RamNode::copy_link_locked(usize offset, std::span<std::byte> out) const
{
    usize copied{};
    for (auto* chunk = link_; chunk && copied < out.size() && offset + copied < metadata_.size; chunk = chunk->next)
    {
        if (offset >= chunk->bytes.size())
        {
            offset -= chunk->bytes.size();
            continue;
        }
        const auto room = chunk->bytes.size() - offset;
        const auto count = room < out.size() - copied ? room : out.size() - copied;
        bulk::copy(out.data() + copied, chunk->bytes.data() + offset, count);
        copied += count;
        offset = 0;
    }
    return copied;
}

Result<usize> RamNode::read_link(std::span<std::byte> out) const
{
    smp::ScopedSpinLock guard(lock_);
    if (metadata_.type != NodeType::symlink)
    {
        return Status::invalid_argument("not a symbolic link");
    }
    const usize count = out.size() < metadata_.size ? out.size() : metadata_.size;
    if (!readonly_ && !data_)
    {
        return copy_link_locked(0, out.first(count));
    }
    const auto source = readonly_ ? readonly_data_ : std::span<const std::byte>{data_->data};
    if (source.size() < count)
    {
        return Status::not_found("retired symlink");
    }
    bulk::copy(out.data(), source.data(), count);
    return count;
}

Result<FileBuffer> RamNode::read(usize offset, usize count) const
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

Result<usize> RamNode::read_chunk(usize offset, std::span<std::byte> out) const
{
    if (out.size() > positioned_bytes)
    {
        out = out.first(positioned_bytes);
    }
    user::native::SharedFileHandle handle;
    {
        OK_PATH_COUNT(read_locks);
        smp::ScopedSpinLock guard(lock_);
        handle = backing_;
        if (!handle)
        {
            if (metadata_.type == NodeType::directory)
            {
                return Status::is_directory();
            }
            if (metadata_.type != NodeType::regular && metadata_.type != NodeType::device
                && metadata_.type != NodeType::symlink)
            {
                return Status::invalid_argument("node is not readable");
            }
            if (offset >= metadata_.size)
            {
                return usize{0};
            }
            const usize available = metadata_.size - offset;
            const usize length = out.size() < available ? out.size() : available;
            if (link_)
            {
                return copy_link_locked(offset, out.first(length));
            }
            if (!data_ && !readonly_)
            {
                return Status::invalid_argument("node has no file storage");
            }
            const auto* bytes = readonly_ ? readonly_data_.data() : data_->data.data();
            bulk::copy(out.data(), bytes + offset, length);
            return length;
        }
    }
    const auto& storage = owner_->storage_;
    return storage.read(*storage.owner, handle, offset, out);
}

Status RamNode::read_image(usize offset, ImageBuffers buffers) const
{
    if (backing())
    {
        return Node::read_image(offset, buffers);
    }
    smp::ScopedSpinLock guard(lock_);
    if (metadata_.type != NodeType::regular || (!readonly_ && !data_))
    {
        return Status::invalid_argument("no executable storage");
    }
    const auto* bytes = readonly_ ? readonly_data_.data() : data_->data.data();
    for (auto buffer : buffers)
    {
        if (offset > metadata_.size || buffer.size() > metadata_.size - offset)
        {
            return Status::invalid_argument("truncated executable");
        }
        bulk::copy(buffer.data(), bytes + offset, buffer.size());
        offset += buffer.size();
    }
    return {};
}

Result<usize> RamNode::write_some(usize& offset, std::span<const std::byte> data, bool at_end)
{
    // The description holds the backing alive. A racing set_times
    // still wins over our automatic mtime when the write returns.
    if (at_end || !backing_)
    {
        return Node::write_some(offset, data, at_end);
    }
    const auto times = times_set_.load(std::memory_order_acquire);
    const auto& storage = owner_->storage_;
    if (auto status = storage.write(*storage.owner, backing_, offset, data); !status)
    {
        return status;
    }
    if (!data.empty())
    {
        stored(times);
    }
    return data.size();
}

Status RamNode::write(usize offset, std::span<const std::byte> data)
{
    u32 times{};
    user::native::SharedFileHandle handle;
    {
        OK_PATH_COUNT(read_locks);
        smp::ScopedSpinLock guard(lock_);
        handle = backing_;
        if (!handle)
        {
            return write_locked(offset, data);
        }
        times = times_set_.load(std::memory_order_relaxed);
    }
    const auto& storage = owner_->storage_;
    auto status = storage.write(*storage.owner, handle, offset, data);
    if (status && !data.empty())
    {
        stored(times);
    }
    return status;
}

// The end of file and the write under one node lock hold.
Result<usize> RamNode::append(std::span<const std::byte> data)
{
    u32 times{};
    if (const auto handle = backing(times))
    {
        const auto& storage = owner_->storage_;
        auto end = storage.append(*storage.owner, handle, data);
        if (end && !data.empty())
        {
            stored(times);
        }
        return end;
    }
    smp::ScopedSpinLock guard(lock_);
    const auto offset = metadata_.size;
    if (auto status = write_locked(offset, data); !status)
    {
        return status;
    }
    return offset;
}

Status RamNode::write_locked(usize offset, std::span<const std::byte> data)
{
    if (readonly_)
    {
        return Status::denied("file has read-only archive backing");
    }
    if (metadata_.type != NodeType::regular && metadata_.type != NodeType::device
        && metadata_.type != NodeType::symlink)
    {
        return Status::invalid_argument("node is not writable");
    }
    if (data_ == nullptr)
    {
        return Status::invalid_argument("node has no file storage");
    }
    if (offset > data_->data.size() || data.size() > data_->data.size() - offset)
    {
        return Status::overflow("file data capacity exceeded");
    }
    if (data.empty())
    {
        return Status::success();
    }
    if (metadata_.size < offset)
    {
        bulk::fill(data_->data.data() + metadata_.size, 0, offset - metadata_.size);
    }
    bulk::move(data_->data.data() + offset, data.data(), data.size());
    if (offset + data.size() > metadata_.size)
    {
        metadata_.size = offset + data.size();
        metadata_.blocks = blocks_for_size(metadata_.size);
        data_->size = metadata_.size;
    }
    changed_locked(true);
    return Status::success();
}

Status RamNode::allocate_to(usize end, bool keep, usize clear_from)
{
    smp::ScopedSpinLock guard(lock_);
    if (readonly_)
    {
        return Status::denied("read-only file");
    }
    if (!data_ || metadata_.type != NodeType::regular)
    {
        return Status::unsupported("no fixed RAM storage");
    }
    if (end > max_file_data)
    {
        return Status::no_space("RAM file capacity exceeded");
    }
    const usize stop = metadata_.size < end ? metadata_.size : end;
    if (clear_from < stop)
    {
        bulk::fill(data_->data.data() + clear_from, 0, stop - clear_from);
        changed_locked(true);
    }
    // The whole buffer is already reserved.
    if (!keep && end > metadata_.size)
    {
        bulk::fill(data_->data.data() + metadata_.size, 0, end - metadata_.size);
        data_->size = metadata_.size = end;
        metadata_.blocks = blocks_for_size(end);
        changed_locked(true);
    }
    return {};
}

Status RamNode::truncate(usize size)
{
    u32 times{};
    if (const auto handle = backing(times))
    {
        const auto& storage = owner_->storage_;
        auto status = storage.resize(*storage.owner, handle, size);
        if (status)
        {
            stored(times);
        }
        return status;
    }
    smp::ScopedSpinLock guard(lock_);
    if (readonly_)
    {
        return Status::denied("read-only file");
    }
    if (data_ == nullptr
        || (metadata_.type != NodeType::regular && metadata_.type != NodeType::device
            && metadata_.type != NodeType::symlink))
    {
        return Status::invalid_argument("node is not a file");
    }
    if (size > max_file_data)
    {
        return Status::overflow("RAM file capacity exceeded");
    }
    if (metadata_.size < size)
    {
        bulk::fill(data_->data.data() + metadata_.size, 0, size - metadata_.size);
    }
    data_->size = metadata_.size = size;
    metadata_.blocks = blocks_for_size(size);
    changed_locked(true);
    return Status::success();
}

Result<PathString> RamNode::directory_path(const Node& root) const
{
    if (root.filesystem_identity() != owner_)
    {
        return Status::not_found("directory belongs to another filesystem");
    }
    if (metadata_.type != NodeType::directory)
    {
        return Status::not_directory("node is not a directory");
    }
    // The walk up parent_ links needs a stable topology.
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr);
    PathString suffix;
    auto* current = this;
    for (usize depth = 0; depth < max_ram_nodes; ++depth)
    {
        if (!current->metadata_.link_count)
        {
            return Status::not_found("directory has been removed");
        }
        if (current == &root)
        {
            return suffix;
        }
        const auto* parent = current->parent_;
        if (!parent)
        {
            return Status::not_found("directory is outside this root");
        }
        std::string_view name;
        for (const auto* entry = parent->first_child_; entry; entry = entry->next)
        {
            if (entry->node == current)
            {
                name = entry->label();
                break;
            }
        }
        if (name.empty())
        {
            return Status::not_found("directory has no live parent entry");
        }
        if (auto status = suffix.prepend_component(name); !status)
        {
            return status;
        }
        current = parent;
    }
    return Status::invalid_argument("directory ancestry is cyclic");
}

Node* RamNode::find_child(std::string_view child, RamNameProbe* probe)
{
    if (metadata_.type != NodeType::directory)
    {
        return nullptr;
    }
    if (child == ".")
    {
        return this;
    }
    if (child == "..")
    {
        return parent_ ? parent_ : (name_.view() == "/" ? this : nullptr);
    }
    auto* entry = child_entry(child);
    if (probe)
    {
        *probe = {this, revision_, entry};
    }
    return entry ? entry->node : nullptr;
}

template <typename Operation>
Result<Node*> RamNode::with_child_identity(
    std::string_view child,
    Operation&& operation,
    const ResolveContext* search,
    notify::Key* parent,
    RamNameProbe* probe
)
{
    // The lookup step retains (or exposes) the child it found while the
    // topology cannot change (spec 4.13).
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr);
    for (;;)
    {
        lock_.lock();
        if (search)
        {
            if (metadata_.type != NodeType::directory)
            {
                lock_.unlock();
                return Status::not_directory("path component is not a directory");
            }
            OK_PATH_COUNT(ram_searches);
            if (search->check_search && !has_access(metadata_, search->credentials, access_execute))
            {
                lock_.unlock();
                return Status::denied("filesystem permission denied");
            }
            if (parent)
            {
                *parent = {owner_, metadata_.attributes.inode};
                search->alias->changes = notify::change_count(*parent).load();
            }
        }
        auto* node = static_cast<RamNode*>(find_child(child, probe));
        if (!node)
        {
            lock_.unlock();
            return Status::not_found("directory entry not found");
        }
        // A child lookup and its '..' lookup may acquire opposite node pairs.
        // Do not wait for the second lock while holding the first; retry the
        // topology lookup after releasing it, so removal can also progress.
        if (node != this && !node->lock_.try_lock())
        {
            lock_.unlock();
            std::atomic_signal_fence(std::memory_order_seq_cst);
            continue;
        }

        struct Unlock
        {
            RamNode *parent, *node;

            ~Unlock()
            {
                if (node != parent)
                {
                    node->lock_.unlock();
                }
                parent->lock_.unlock();
            }
        } unlock{this, node};

        return operation(*node);
    }
}

Node* RamNode::lookup(std::string_view child)
{
    auto found = with_child_identity(
        child,
        [](RamNode& node) -> Result<Node*>
        {
            node.borrowed_identity_exposed_ = true;
            return static_cast<Node*>(&node);
        }
    );
    return found ? found.value() : nullptr;
}

Result<Node*> RamNode::lookup_child_retained(std::string_view child)
{
    return lookup_retained<false>(child);
}

template <bool Changing>
Result<Node*> RamNode::lookup_retained(
    std::string_view child,
    [[maybe_unused]] bool final,
    NodeType* type,
    const ResolveContext* search,
    notify::Key* parent,
    RamNameProbe* probe
)
{
    if (child.size() >= max_path_segment && child != "." && child != "..")
    {
        return Status::name_too_long("RAM name exceeds 255 bytes");
    }
    [[maybe_unused]] const bool ordinary = owner_ && child != "." && child != "..";
#if defined(OK_RAM_DIRECTORY_INDEX)
    if (!probe && !search && ordinary && index_.load(std::memory_order_relaxed) && smp::rcu_reader_available())
    {
        Node* found = nullptr;
        if constexpr (Changing)
        {
            found = RamDirectoryIndex::try_retain_for_change(*this, child, type);
        }
        else
        {
            smp::RcuReadGuard guard;
            if (auto* index = guard.load(index_))
            {
                found = index->try_retain(*this, child, type);
            }
        }
        if (found)
        {
#if defined(OK_LOCK_DEBUG)
            record_ram_lookup(Changing ? &RamLookupCpu::change_hits : &RamLookupCpu::rcu_hits);
#endif
            return found;
        }
    }
#endif
    [[maybe_unused]] bool positive = false;
    auto result = with_child_identity(
        child,
        [&](RamNode& node) -> Result<Node*>
        {
            if (auto status = node.retain_locked(); !status)
            {
                return status;
            }
            if (type)
            {
                *type = node.metadata_.type;
            }
            positive = ordinary && node.metadata_.type != NodeType::symlink;
#if defined(OK_RAM_DIRECTORY_INDEX)
            if (positive && (!Changing || !final))
            {
                RamDirectoryIndex::remember(*this, node);
            }
#endif
            return static_cast<Node*>(&node);
        },
        search,
        parent,
        probe
    );
#if defined(OK_LOCK_DEBUG)
    // with_child_identity holds topology once across all its node retries.
    if (ordinary)
    {
        record_ram_lookup(positive ? &RamLookupCpu::positive_locked : &RamLookupCpu::other_locked);
    }
#endif
    return result;
}

Status RamNode::create(std::string_view, NodeType)
{
    return Status::unsupported("create must be routed through VirtualFileSystem");
}

Status RamNode::chmod(u32 mode)
{
    smp::ScopedSpinLock guard(lock_);
    metadata_.mode = node_type_mode(metadata_.type) | (mode & mode_permission_mask);
    changed_locked(false);
    return Status::success();
}

ModeChangeResult RamNode::change_mode(u32 mode, user::Credentials caller)
{
    smp::ScopedSpinLock guard(lock_);
    if (!used_ || (!metadata_.link_count && !references_))
    {
        return ModeChangeResult::failure(Status::not_found("RAM node is unlinked and closed"));
    }
    if (metadata_.type == NodeType::symlink)
    {
        return ModeChangeResult::unavailable();
    }
    const auto decision = mode_change_policy(metadata_.uid, metadata_.gid, mode, caller);
    if (!decision.authorized)
    {
        return ModeChangeResult::failure(Status::permission("only the owner can chmod a RAM node"));
    }
    metadata_.mode = node_type_mode(metadata_.type) | decision.permissions;
    changed_locked(false);
    return ModeChangeResult::applied();
}

// Root only, and as on Linux an ownership change drops the set-ID bits. /run
// needs it: a session's runtime directory is made by a root service and given
// to the user.
ModeChangeResult RamNode::change_owner(u32 uid, u32 gid, user::Credentials caller)
{
    smp::ScopedSpinLock guard(lock_);
    if (!used_ || (!metadata_.link_count && !references_))
    {
        return ModeChangeResult::failure(Status::not_found("RAM node is unlinked and closed"));
    }
    const auto decision = owner_change_policy(metadata_.uid, metadata_.gid, metadata_.mode, uid, gid, caller);
    if (!decision.authorized)
    {
        return ModeChangeResult::failure(Status::permission("RAM node ownership change requires root"));
    }
    metadata_.uid = decision.uid;
    metadata_.gid = decision.gid;
    if (metadata_.type == NodeType::regular)
    {
        metadata_.mode = node_type_mode(metadata_.type) | decision.permissions;
    }
    changed_locked(false);
    return ModeChangeResult::applied();
}

Status RamNode::chown(u32 uid, u32 gid)
{
    smp::ScopedSpinLock guard(lock_);
    metadata_.uid = uid;
    metadata_.gid = gid;
    changed_locked(false);
    return Status::success();
}

Result<DirectoryListing> RamNode::list(DirectoryReadIntent intent) const
{
    auto listing = list_from(0, intent);
    if (listing && listing.value().count == listing.value().entries.size())
    {
        smp::ScopedSpinLock guard(lock_);
        if (child_count_ > listing.value().entries.size())
        {
            return Status::overflow("directory listing capacity exceeded");
        }
    }
    return listing;
}

Result<DirectoryListing> RamNode::list_from(usize start, DirectoryReadIntent intent) const
{
    // The topology pins the entry list. Not the directory's own lock: the
    // children's locks are taken below, and a rename takes the locks of two
    // directories in address order, which can be child before parent.
    const TopologyGuard topology(owner_ ? &owner_->ram_topology_ : nullptr);
    std::optional<smp::ScopedSpinLock> guard;
    if (!owner_)
    {
        guard.emplace(lock_);
    }
    if (metadata_.type != NodeType::directory)
    {
        return Status::invalid_argument("node is not a directory");
    }
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    if (start >= child_count_)
    {
        return result;
    }
    // Short output buffers may resume part-way through the previous page.
    const bool resume = cursor_ && (start >= cursor_offset_ || cursor_offset_ - start < start);
    auto* child = resume ? cursor_ : first_child_;
    usize index = resume ? cursor_offset_ : 0;
    for (; index > start; --index)
    {
        OK_PATH_COUNT(directory_skips);
        child = child->previous;
    }
    for (; index < start; ++index)
    {
        OK_PATH_COUNT(directory_skips);
        child = child->next;
    }
    for (; child && listing.count < listing.entries.size(); child = child->next)
    {
        OK_PATH_COUNT(directory_entries);
        auto& entry = listing.entries[listing.count++];
        if (auto status = entry.name.assign(child->label()); !status.ok())
        {
            return status;
        }
        if (owner_ && intent == DirectoryReadIntent::dirents)
        {
            // Type and inode are immutable while this entry is linked.
            const auto& metadata = static_cast<RamNode*>(child->node)->metadata_;
            entry.metadata.type = metadata.type;
            entry.metadata.attributes.inode = metadata.attributes.inode;
            entry.metadata.attributes.mark(Attribute::inode);
        }
        else
        {
            entry.metadata = child->node->metadata();
        }
    }
    cursor_ = child ? child : last_child_;
    cursor_offset_ = child ? start + listing.count : child_count_ - 1;
    return result;
}

// The pools and the storage are shared by every RAM filesystem of the VFS, so
// each reports the same counts.
Result<FilesystemStatistics> Node::filesystem_statistics() const
{
    const auto data = query_metadata();
    if (!data)
    {
        return data.status();
    }
    FilesystemStatistics out{.block_size = 4096, .name_max = max_path_segment - 1};
    switch (data.value().provider.type)
    {
        case ProviderType::devfs:
            out.type = 0x01021994; // devtmpfs answers as tmpfs.
            return out;
        case ProviderType::proc:
            out.type = 0x9fa0;
            return out;
        case ProviderType::sysfs:
            out.type = 0x62656572;
            return out;
        default:
            return Status::unsupported("filesystem statistics unavailable");
    }
}

Result<FilesystemStatistics> RamNode::filesystem_statistics() const
{
    if (!owner_)
    {
        return Status::unsupported("RAM node has no owning filesystem");
    }
    return owner_->ram_statistics();
}

FilesystemStatistics VirtualFileSystem::ram_statistics() const
{
    // fstatfs asks without namespace admission, also while the storage is bound.
    const auto storage = [&]
    {
        smp::ScopedSpinLock pool(ram_pool_);
        return storage_;
    }();
    const auto usage = storage.owner ? storage.usage(*storage.owner) : user::native::ShmStorage::Usage{};
    smp::ScopedSpinLock pool(ram_pool_);
    const usize files = storage.owner ? max_ram_nodes : built_in_ram_nodes;
    FilesystemStatistics out{
        .type = 0x01021994,
        .block_size = max_file_data,
        .blocks = max_ram_file_buffers,
        .files = files,
        .name_max = max_path_segment - 1
    };
    out.free_files = files - node_count_;
    for (usize i = 0; i < node_count_; ++i)
    {
        const auto& node = pooled_node(i);
        const bool free = node.reusable();
        out.free_files += free;
        // A closed, unlinked file's buffer is reclaimed by the next allocation.
        out.free_blocks += free && node.data_;
    }
    for (const bool used : file_buffer_used_)
    {
        out.free_blocks += !used;
    }
    if (storage.owner)
    {
        out.blocks = usage.limit;
        out.free_blocks = usage.limit > usage.used ? usage.limit - usage.used : 0;
    }
    out.available_blocks = out.free_blocks;
    return out;
}

Result<u64> VirtualFileSystem::enter_operation(OperationContention* contention, OperationMode mode) const
{
    // Namespace operations hold the gate shared and run without the kernel
    // lock since WP7a; mount, detach and the boot imports hold it exclusive
    // under the kernel lock. The gate is only tried: an exclusive holder or a
    // re-entry on this CPU is contention the caller defers, as before. A free
    // call that meets it runs again under the kernel lock, which the mount's
    // holder keeps until it leaves (nothing changed yet).
    const bool entered =
        mode == OperationMode::exclusive ? namespace_.try_enter_exclusive() : namespace_.try_enter_shared();
    if (!entered)
    {
        static_cast<void>(smp::request_locked_retry());
    }
    smp::ScopedSpinLock guard(lock_);
    if (!entered)
    {
        if (contention)
        {
            contention->owner_ = this;
            contention->serial_ = operation_serial_;
        }
        return Status::busy("VFS operation requires deferred retry");
    }
    if (operation_serial_ == ~u64{0})
    {
        if (mode == OperationMode::exclusive)
        {
            namespace_.leave_exclusive();
        }
        else
        {
            namespace_.leave_shared();
        }
        return Status::overflow("VFS operation serial exhausted");
    }
    OK_PATH_COUNT(admissions);
    return ++operation_serial_;
}

void VirtualFileSystem::leave_operation(u64) const
{
    if (namespace_.owned_exclusive_by_current_cpu())
    {
        namespace_.leave_exclusive();
    }
    else if (namespace_.owned_by_current_cpu())
    {
        namespace_.leave_shared();
    }
    else
    {
        return;
    }
    // The last holder makes the deferred operations ready.
    smp::ScopedSpinLock guard(lock_);
    static_assert(operation_wait_capacity <= 32);
    if (!waiting_ || operation_active())
    {
        return;
    }
    while (waiting_)
    {
        OK_PATH_COUNT(wait_slots);
        operation_waits_[lowest_bit(waiting_)].phase = OperationWaitPhase::ready;
        waiting_ &= waiting_ - 1;
    }
}

Result<bool> VirtualFileSystem::queue_operation_wait(sched::WaitTicket ticket)
{
    if (!ticket.owner || !ticket.thread || !ticket.generation)
    {
        return Status::invalid_argument("VFS operation wait ticket");
    }
    smp::ScopedSpinLock guard(lock_);
    if (!operation_active())
    {
        return false;
    }
    OperationWait* available{};
    for (auto& wait : operation_waits_)
    {
        if (wait.phase == OperationWaitPhase::unused)
        {
            if (!available)
            {
                available = &wait;
            }
            continue;
        }
        if (wait.ticket.owner == ticket.owner && wait.ticket.thread == ticket.thread)
        {
            return Status::already_exists("VFS thread wait must be drained before rearming");
        }
    }
    if (!available)
    {
        return Status::no_memory("VFS operation wait capacity");
    }
    waiting_ |= 1u << (available - operation_waits_.data());
    *available = {ticket, OperationWaitPhase::waiting};
    return true;
}

Result<sched::WaitTicket> VirtualFileSystem::take_ready_operation_wait()
{
    smp::ScopedSpinLock guard(lock_);
    for (auto& wait : operation_waits_)
    {
        if (wait.phase == OperationWaitPhase::ready && !wait.consumer)
        {
            const auto ticket = wait.ticket;
            wait = {};
            return ticket;
        }
    }
    return Status::not_found("VFS has no ready operation wait");
}

Status VirtualFileSystem::cancel_operation_wait(sched::WaitTicket ticket)
{
    smp::ScopedSpinLock guard(lock_);
    for (auto& wait : operation_waits_)
    {
        if (wait.phase != OperationWaitPhase::unused && wait.ticket == ticket && !wait.consumer)
        {
            waiting_ &= ~(1u << (&wait - operation_waits_.data()));
            wait = {};
            return {};
        }
    }
    return Status::not_found("VFS operation wait ticket is stale");
}

Result<bool> VirtualFileSystem::queue_certified_operation_wait(
    OperationContention&& contention,
    sched::WaitTicket ticket,
    const void* consumer
)
{
    const auto* owner = std::exchange(contention.owner_, nullptr);
    const u64 serial = std::exchange(contention.serial_, 0);
    if (owner != this || !serial || !consumer || !ticket.owner || !ticket.thread || !ticket.generation)
    {
        return Status::denied("certified VFS enqueue has no exact contention owner");
    }
    smp::ScopedSpinLock guard(lock_);
    // A successor operation is not the operation this failed attempt observed.
    if (!operation_active() || operation_serial_ != serial)
    {
        return false;
    }
    OperationWait* available{};
    for (auto& wait : operation_waits_)
    {
        if (wait.phase == OperationWaitPhase::unused)
        {
            if (!available)
            {
                available = &wait;
            }
            continue;
        }
        if (wait.ticket.owner == ticket.owner && wait.ticket.thread == ticket.thread)
        {
            return Status::already_exists("VFS thread wait must be drained before rearming");
        }
    }
    if (!available)
    {
        return Status::no_memory("VFS operation wait capacity");
    }
    waiting_ |= 1u << (available - operation_waits_.data());
    *available = {ticket, OperationWaitPhase::waiting, consumer};
    return true;
}

Result<sched::WaitTicket> VirtualFileSystem::take_ready_certified_operation_wait(const void* consumer)
{
    if (!consumer)
    {
        return Status::denied("certified VFS drain has no consumer");
    }
    smp::ScopedSpinLock guard(lock_);
    for (auto& wait : operation_waits_)
    {
        if (wait.phase == OperationWaitPhase::ready && wait.consumer == consumer)
        {
            const auto ticket = wait.ticket;
            wait = {};
            return ticket;
        }
    }
    return Status::not_found("VFS consumer has no ready operation wait");
}

Status VirtualFileSystem::cancel_certified_operation_wait(sched::WaitTicket ticket, const void* consumer)
{
    if (!consumer)
    {
        return Status::denied("certified VFS cancel has no consumer");
    }
    smp::ScopedSpinLock guard(lock_);
    for (auto& wait : operation_waits_)
    {
        if (wait.phase != OperationWaitPhase::unused && wait.ticket == ticket && wait.consumer == consumer)
        {
            waiting_ &= ~(1u << (&wait - operation_waits_.data()));
            wait = {};
            return {};
        }
    }
    return Status::not_found("certified VFS operation wait ticket is stale");
}

VirtualFileSystem::MetadataAdmission VirtualFileSystem::try_stat_absolute(
    std::string_view path,
    Credentials credentials,
    FinalComponent policy
)
{
    if (path.empty() || path.front() != '/'
        || (policy != FinalComponent::follow && policy != FinalComponent::no_follow))
    {
        return MetadataAdmission(Status::unsupported("private admission stat requires an absolute path"));
    }
    OperationContention contention;
    OperationGuard operation(*this, &contention);
    if (!operation)
    {
        return MetadataAdmission(operation.status(), std::move(contention));
    }
    const ResolveContext context{.credentials = credentials, .check_search = true};
    return MetadataAdmission(stat_unlocked(context, path, policy));
}

VirtualFileSystem::VirtualFileSystem()
{
    static_cast<void>(identities_.admit(this));
    root_ = allocate_node("/", NodeType::directory);
    auto* dev = allocate_node("dev", NodeType::directory);
    auto* tmp = allocate_node("tmp", NodeType::directory);
    if (root_ != nullptr && dev != nullptr)
    {
        static_cast<void>(root_->attach_child(*dev));
    }
    if (root_ != nullptr && tmp != nullptr)
    {
        static_cast<void>(root_->attach_child(*tmp));
        static_cast<void>(tmp->chmod(01777));
    }
}

VirtualFileSystem::~VirtualFileSystem()
{
#if defined(OK_RAM_DIRECTORY_INDEX)
    // Destruction excludes new walks, including on the uncovered root.
    for (usize i = 0; i < node_count_; ++i)
    {
        RamDirectoryIndex::Retirement retired;
        retired.invalidate(pooled_node(i));
    }
#endif
    OperationGuard operation(*this);
    if (!operation)
    {
        return;
    }
    for (auto& entry : mounts_)
    {
        if (entry.phase == MountPhase::owned_ram)
        {
            static_cast<void>(retire_ram_tree(*static_cast<RamNode*>(entry.root)));
        }
    }
    // Destruction is externally serialized. Remove the entire namespace before
    // callbacks, then retire later attachments before their covered providers.
    {
        smp::ScopedSpinLock guard(lock_);
        for (auto& entry : mounts_)
        {
            if (entry.attached())
            {
                set_mount_phase(entry, MountPhase::detached);
            }
            entry.root = entry.covered = nullptr;
        }
    }
    for (usize i = mounts_.size(); i; --i)
    {
        auto& entry = mounts_[i - 1];
        if (entry.root_reference)
        {
            static_cast<void>(entry.root_reference->release());
            entry.root_reference.reset();
        }
        if (entry.ram_root_reference)
        {
            static_cast<void>(entry.ram_root_reference->release());
            entry.ram_root_reference.reset();
        }
        if (entry.covered_reference)
        {
            static_cast<void>(entry.covered_reference->release());
            entry.covered_reference.reset();
        }
    }
    static_cast<void>(release_contents());
    for (auto* page : node_pages_)
    {
        if (page)
        {
            std::destroy_n(page, nodes_per_page);
            storage_.return_page(*storage_.owner, page);
        }
    }
}

RamNode* VirtualFileSystem::ram_node(Node* node)
{
    // Node is RamNode's only base, at offset zero.
    const auto offset = reinterpret_cast<uptr>(node) - reinterpret_cast<uptr>(nodes_.data());
    if (offset < sizeof(nodes_))
    {
        return offset % sizeof(RamNode) == 0 ? &nodes_[offset / sizeof(RamNode)] : nullptr;
    }
    return node && node->ram_ && static_cast<RamNode*>(node)->owner_ == this ? static_cast<RamNode*>(node) : nullptr;
}

bool VirtualFileSystem::mount_point_busy(std::string_view path, PathHandle target) const
{
    // An alias crosses the existing mount before resolution returns.
    for (usize i = 0; i < mounts_.size(); ++i)
    {
        const auto& entry = mounts_[i];
        if (entry.attached() && (entry.path.view() == path || target == PathHandle{entry.root, i + 1}))
        {
            return true;
        }
    }
    return false;
}

Status VirtualFileSystem::mount_borrowed(std::string_view path, Node& root)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    auto root_metadata = root.query_metadata();
    if (!root_metadata)
    {
        return root_metadata.status();
    }
    if (path.size() >= path_capacity)
    {
        return Status::name_too_long("mount path exceeds capacity");
    }
    if (path.empty() || path.front() != '/' || (path.size() > 1 && path.back() == '/')
        || root_metadata.value().type != NodeType::directory)
    {
        return Status::invalid_argument("invalid mount root");
    }
    usize cursor = 0;
    std::string_view segment;
    while (next_segment(path, cursor, segment))
    {
        if (segment == "." || segment == "..")
        {
            return Status::invalid_argument("mount path must be canonical");
        }
    }
    if (path.find("//") != std::string_view::npos)
    {
        return Status::invalid_argument("mount path must be canonical");
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::no_symlinks);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Status
        {
            const auto covered_mount_id = resolved.value().object.mount_id;
            auto* covered = resolved.value().object.node;
            auto covered_metadata = covered->query_metadata();
            if (!covered_metadata)
            {
                return covered_metadata.status();
            }
            if (covered_metadata.value().type != NodeType::directory)
            {
                return Status::not_found("mount point is not a directory");
            }
            if (mount_point_busy(path, resolved.value().object))
            {
                return Status::busy("mount point is already mounted");
            }
            for (auto& entry : mounts_)
            {
                if (entry.phase == MountPhase::unused)
                {
                    if (auto status = entry.path.assign(path); !status.ok())
                    {
                        return status;
                    }
                    // Stage admission before irreversible exposure. Only this operation can publish.
                    auto identities = identities_;
                    if (const auto* provider = root.filesystem_identity())
                    {
                        if (auto identity = identities.admit(provider); !identity)
                        {
                            return identity.status();
                        }
                    }
                    // A supported provider records permanent raw publication even when
                    // this Node came from a retained path. Unsupported providers keep
                    // their explicit external-lifetime compatibility contract.
                    if (auto status = root.retain(); !status)
                    {
                        return status;
                    }
                    PathReference root_hold({&root, 0});
                    // The table keeps the root and the covered node as raw pointers
                    // with no reference, so neither provider may recycle them.
                    if (auto status = with_reference(
                            root_hold,
                            [&]() -> Status
                            {
                                for (auto* node : {&root, covered})
                                {
                                    if (auto exposed = node->expose_borrowed_identity();
                                        !exposed && exposed.code() != StatusCode::unsupported)
                                    {
                                        return exposed;
                                    }
                                }
                                return Status::success();
                            }
                        );
                        !status)
                    {
                        return status;
                    }
                    if (auto status = resolved.value().retained->release(); !status)
                    {
                        return status;
                    }
                    {
                        smp::ScopedSpinLock guard(lock_);
                        identities_ = identities;
                        entry.root = &root;
                        entry.provider = root_metadata.value().provider;
                        entry.covered = covered;
                        entry.covered_mount_id = covered_mount_id;
                        set_mount_phase(entry, MountPhase::borrowed);
                    }
                    return Status::success();
                }
            }
            return Status::no_memory("mount table full");
        }
    );
}

Result<VfsMountHandle> VirtualFileSystem::mount_owned(std::string_view path, MountedRootReference root)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    // Parameter destruction follows local guard destruction. Consume explicitly
    // so every fallible cleanup still belongs to this operation's admission.
    auto finish_root = [&](Result<VfsMountHandle> result) -> Result<VfsMountHandle>
    {
        if (root.original_anchor_)
        {
            return preserve_operation(std::move(result), root.release());
        }
        return result;
    };
    if (!operation)
    {
        return finish_root(operation.status());
    }
    auto node = root.node_for_mount();
    if (!node)
    {
        return finish_root(node.status());
    }
    auto root_metadata = node.value()->query_metadata();
    if (!root_metadata)
    {
        return finish_root(root_metadata.status());
    }
    if (path.size() >= path_capacity)
    {
        return finish_root(Status::name_too_long("mount path exceeds capacity"));
    }
    if (path.empty() || path.front() != '/' || (path.size() > 1 && path.back() == '/')
        || root_metadata.value().type != NodeType::directory)
    {
        return finish_root(Status::invalid_argument("invalid mount root"));
    }
    usize cursor = 0;
    std::string_view segment;
    while (next_segment(path, cursor, segment))
    {
        if (segment == "." || segment == "..")
        {
            return finish_root(Status::invalid_argument("mount path must be canonical"));
        }
    }
    if (path.find("//") != std::string_view::npos)
    {
        return finish_root(Status::invalid_argument("mount path must be canonical"));
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::no_symlinks);
    if (!resolved)
    {
        return finish_root(resolved.status());
    }
    auto attach = [&]() -> Result<VfsMountHandle>
    {
        auto* covered = resolved.value().object.node;
        auto covered_metadata = covered->query_metadata();
        if (!covered_metadata)
        {
            return covered_metadata.status();
        }
        if (covered_metadata.value().type != NodeType::directory)
        {
            return Status::not_found("mount point is not a directory");
        }
        if (mount_point_busy(path, resolved.value().object))
        {
            return Status::busy("mount point is already mounted");
        }
        usize index = 0;
        while (index < mounts_.size() && mounts_[index].phase != MountPhase::unused)
        {
            ++index;
        }
        if (index == mounts_.size())
        {
            return Status::no_memory("mount table full");
        }
        auto identities = identities_;
        if (const auto* provider = node.value()->filesystem_identity())
        {
            if (auto identity = identities.admit(provider); !identity)
            {
                return identity.status();
            }
        }
        if (auto status = root.validate_for_mount(); !status)
        {
            return status;
        }
        {
            smp::ScopedSpinLock guard(lock_);
            identities_ = identities;
            auto& entry = mounts_[index];
            static_cast<void>(entry.path.assign(path)); // Already bounded by resolution.
            entry.root = node.value();
            entry.provider = root_metadata.value().provider;
            entry.covered = covered;
            entry.covered_mount_id = resolved.value().object.mount_id;
            entry.root_reference.emplace(std::move(root));
            entry.covered_reference.emplace(std::move(*resolved.value().retained));
            set_mount_phase(entry, MountPhase::owned);
        }
        return VfsMountHandle(*this, index + 1);
    };
    auto result = attach();
    auto cleanup = resolved.value().retained->release();
    return finish_root(preserve_operation(std::move(result), cleanup));
}

// Boot selects the root and covers /dev before installing this mount.
Status VirtualFileSystem::mount_shm(user::native::ShmStorage storage)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    if (shm_mount_.valid())
    {
        return Status::busy("shared memory is already mounted");
    }
    if (storage.owner
        && (!storage.create || !storage.release || !storage.extent || !storage.usage || !storage.read || !storage.write
            || !storage.append || !storage.resize || !storage.take_page || !storage.return_page))
    {
        return Status::invalid_argument("shared memory provider is incomplete");
    }
    // Open nodes can outlive detach and keep calling their original provider.
    if (storage_.owner && (storage_.owner != storage.owner || storage_.resize != storage.resize))
    {
        return Status::busy("shared memory provider is already bound");
    }
    // Also without a mount point: the other RAM filesystems use it as well.
    if (!storage_.owner)
    {
        smp::ScopedSpinLock pool(ram_pool_);
        storage_ = storage;
    }
    constexpr std::string_view path = "/dev/shm";
    RamNode* created_under = nullptr;
    const Node* created_point = nullptr;
    auto point = resolve_unlocked({}, path, FinalComponent::no_symlinks);
    if (point)
    {
        if (auto status = point.value().retained->release(); !status)
        {
            return status;
        }
    }
    else
    {
        if (point.status().code() != StatusCode::not_found)
        {
            return point.status();
        }
        // Never create a persistent directory on the selected root or a covered /dev.
        if (root_handle().mount_id)
        {
            return {};
        }
        auto parent = resolve_unlocked({}, "/dev", FinalComponent::no_symlinks);
        if (!parent)
        {
            return parent.status();
        }
        const auto handle = parent.value().object;
        if (auto status = parent.value().retained->release(); !status)
        {
            return status;
        }
        created_under = handle.mount_id ? nullptr : ram_node(handle.node);
        if (!created_under)
        {
            return {};
        }
        // The exclusive namespace gate keeps the free slot reserved through attach.
        usize index{};
        while (index < mounts_.size() && mounts_[index].phase != MountPhase::unused)
        {
            ++index;
        }
        if (index == mounts_.size())
        {
            return Status::no_memory("mount table full");
        }
        auto created = create_unlocked({}, path, NodeType::directory, 0755u, default_uid, default_gid, {}, false);
        if (!created)
        {
            return created.status();
        }
        created_point = created.value().node();
        if (auto status = created.value().release(); !status)
        {
            return status;
        }
    }
    auto mounted = mount_ram_unlocked(path, 01777, 0, 0);
    if (!mounted)
    {
        if (created_under)
        {
            if (auto detached = created_under->detach_child("shm", *created_point); !detached)
            {
                return detached.status();
            }
        }
        return mounted.status();
    }
    shm_mount_ = mounted.value();
    return {};
}

Status VirtualFileSystem::detach_shm()
{
    if (!shm_mount_.valid())
    {
        return {};
    }
    auto status = detach(shm_mount_);
    if (status)
    {
        shm_mount_ = {};
    }
    return status;
}

Result<VfsMountHandle> VirtualFileSystem::mount_ram_owned(std::string_view path, u32 mode, u32 uid, u32 gid)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    return mount_ram_unlocked(path, mode, uid, gid);
}

Result<VfsMountHandle> VirtualFileSystem::mount_ram_unlocked(std::string_view path, u32 mode, u32 uid, u32 gid)
{
    if (path.size() >= path_capacity)
    {
        return Status::name_too_long("mount path exceeds capacity");
    }
    if (path.empty() || path.front() != '/' || (path.size() > 1 && path.back() == '/')
        || path.find("//") != std::string_view::npos || (mode & ~mode_permission_mask))
    {
        return Status::invalid_argument("invalid RAM mount path or permissions");
    }
    usize cursor = 0;
    std::string_view segment;
    while (next_segment(path, cursor, segment))
    {
        if (segment == "." || segment == "..")
        {
            return Status::invalid_argument("RAM mount path must be canonical");
        }
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::no_symlinks);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Result<VfsMountHandle>
        {
            auto* covered = resolved.value().object.node;
            auto metadata = covered->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            if (metadata.value().type != NodeType::directory)
            {
                return Status::not_directory("RAM mount point is not a directory");
            }
            if (!metadata.value().link_count)
            {
                return Status::not_found("RAM mount point was removed");
            }
            if (mount_point_busy(path, resolved.value().object))
            {
                return Status::busy("RAM mount point is already mounted");
            }
            usize index = 0;
            while (index < mounts_.size() && mounts_[index].phase != MountPhase::unused)
            {
                ++index;
            }
            if (index == mounts_.size())
            {
                return Status::no_memory("mount table full");
            }
            auto* root = allocate_node("/", NodeType::directory);
            if (!root)
            {
                return Status::no_space("RAM mount node pool exhausted");
            }
            static_cast<void>(root->chmod(mode));
            static_cast<void>(root->chown(uid, gid));
            if (auto status = root->retain(); !status)
            {
                root->discard();
                return status;
            }
            PathReference root_hold({root, index + 1});
            // The root retain and all fallible provider work precede publication.
            {
                smp::ScopedSpinLock guard(lock_);
                auto& entry = mounts_[index];
                static_cast<void>(entry.path.assign(path)); // Already bounded by resolution.
                entry.root = root;
                entry.covered = covered;
                entry.covered_mount_id = resolved.value().object.mount_id;
                entry.ram_root_reference.emplace(std::move(root_hold));
                entry.covered_reference.emplace(std::move(*resolved.value().retained));
                set_mount_phase(entry, MountPhase::owned_ram);
                ++ram_mounts_;
            }
            return VfsMountHandle(*this, index + 1);
        }
    );
}

Status VirtualFileSystem::retire_ram_tree(RamNode& root)
{
    if (!ram_node(&root))
    {
        return Status::unsupported("RAM mount root is a foreign node");
    }
    // Validate the tree before removing any entry. Namespace admission excludes
    // topology mutation; no external provider callback is involved. A
    // directory has one name, its embedded entry, so the walk needs no list:
    // from a directory it goes on behind that entry.
    auto* directory = &root;
    const RamNode::Child* child = nullptr;
    usize entered = 1;
    const auto enter = [&](RamNode& next) -> Status
    {
        if (++entered > max_ram_nodes + 1)
        {
            return Status::fault("RAM mount directory topology is cyclic or aliased");
        }
        smp::ScopedSpinLock guard(next.lock_);
        if (next.metadata_.type != NodeType::directory)
        {
            return Status::fault("RAM mount root is not a directory");
        }
        directory = &next;
        child = next.first_child_;
        return {};
    };
    if (auto status = enter(root); !status)
    {
        return status;
    }
    for (;;)
    {
        if (!child)
        {
            if (directory == &root)
            {
                break;
            }
            child = directory->entry_.next;
            directory = directory->parent_;
            continue;
        }
        auto* node = ram_node(child->node);
        if (!node)
        {
            return Status::unsupported("RAM mount contains a foreign node");
        }
        if (node->metadata_.type != NodeType::directory)
        {
            child = child->next;
            continue;
        }
        if (child != &node->entry_ || node->parent_ != directory || node == &root)
        {
            return Status::fault("RAM mount directory topology is cyclic or aliased");
        }
        if (auto status = enter(*node); !status)
        {
            return status;
        }
    }
    // Admission is exclusive. Retiring the tree must not look like individual unlinks.
    for (usize i = 0; i < mounts_.size(); ++i)
    {
        if (mounts_[i].root == &root)
        {
            notify::Batch{}.detach(this, i + 1);
            break;
        }
    }
    // A refused release of contents does not stop the removal.
    Status result{};
    for (directory = &root; directory != &root || directory->first_child_;)
    {
        auto* entry = directory->first_child_;
        auto* parent = directory;
        if (!entry)
        {
            parent = directory->parent_;
            entry = &directory->entry_;
        }
        else if (auto* node = ram_node(entry->node); node->first_child_)
        {
            directory = node;
            continue;
        }
        const FixedString<name_capacity> name(entry->label());
        user::native::SharedFileHandle handle{};
        {
            auto& node = *ram_node(entry->node);
            smp::ScopedSpinLock guard(node.lock_);
            if (node.metadata_.link_count == 1 && !node.references_)
            {
                handle = std::exchange(node.backing_, {});
            }
        }
        const auto detached = parent->detach_child(name.view(), *entry->node);
        const auto released = handle ? storage_.release(*storage_.owner, handle) : Status{};
        if (!detached)
        {
            return detached.status();
        }
        if (!released && result)
        {
            result = released;
        }
        directory = parent;
    }
    smp::ScopedSpinLock guard(root.lock_);
    root.metadata_.link_count = 0;
    root.parent_ = nullptr;
    return result;
}

Status VirtualFileSystem::retire_ram_contents()
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    return release_contents();
}

Status VirtualFileSystem::release_contents()
{
    Status result{};
    for (usize i = 0; i < node_count_; ++i)
    {
        auto& node = pooled_node(i);
        user::native::SharedFileHandle handle{};
        void* page{};
        {
            smp::ScopedSpinLock guard(node.lock_);
            handle = std::exchange(node.backing_, {});
            page = node.take_link_locked();
        }
        if (page)
        {
            storage_.return_page(*storage_.owner, page);
        }
        if (handle)
        {
            if (auto status = storage_.release(*storage_.owner, handle); !status && result)
            {
                result = status;
            }
        }
    }
    return result;
}

Status VirtualFileSystem::preflight_owned_mounts(std::span<const OwnedMountExpectation> expected) const
{
    smp::ScopedSpinLock guard(lock_);
    if (operation_active())
    {
        return Status::busy("mount inventory has an active namespace operation");
    }
    if (expected.size() > mounts_.size())
    {
        return Status::invalid_argument("mount inventory exceeds attachment capacity");
    }
    for (usize index = 0; index < expected.size(); ++index)
    {
        const auto& requirement = expected[index];
        const auto mount = requirement.attachment;
        if (mount.owner_ != this || !mount.id_ || mount.id_ > mounts_.size())
        {
            return Status::bad_descriptor("mount inventory has a foreign or invalid attachment");
        }
        for (usize prior = 0; prior < index; ++prior)
        {
            if (expected[prior].attachment.id_ == mount.id_)
            {
                return Status::invalid_argument("mount inventory repeats an attachment");
            }
        }
        const auto parent = requirement.covered_mount;
        if ((parent.owner_ || parent.id_) && (parent.owner_ != this || !parent.id_ || parent.id_ > mounts_.size()))
        {
            return Status::bad_descriptor("mount inventory has a foreign or invalid parent");
        }
        const auto& entry = mounts_[mount.id_ - 1];
        if (!entry.attached())
        {
            return Status::bad_descriptor("mount inventory attachment is detached or unavailable");
        }
        if (entry.phase == MountPhase::borrowed)
        {
            return Status::unsupported("mount inventory contains a borrowed attachment");
        }
        if (requirement.kind != OwnedMountKind::provider && requirement.kind != OwnedMountKind::ram)
        {
            return Status::invalid_argument("mount inventory kind is invalid");
        }
        const auto phase = requirement.kind == OwnedMountKind::provider ? MountPhase::owned : MountPhase::owned_ram;
        if (entry.phase != phase || entry.path.view() != requirement.path || entry.covered_mount_id != parent.id_)
        {
            return Status::invalid_argument("mount inventory attachment kind, path or parent differs");
        }
        if (!entry.root || !entry.covered || !entry.covered_reference
            || entry.covered_reference->handle() != PathHandle{entry.covered, entry.covered_mount_id})
        {
            return Status::fault("mount inventory covered ownership differs");
        }
        if (entry.phase == MountPhase::owned)
        {
            if (!entry.root_reference || !entry.root_reference->valid() || entry.ram_root_reference
                || entry.root_reference->root_ != entry.root)
            {
                return Status::fault("mount inventory provider ownership differs");
            }
        }
        else if (
            !entry.ram_root_reference || entry.root_reference
            || entry.ram_root_reference->handle() != PathHandle{entry.root, mount.id_}
        )
        {
            return Status::fault("mount inventory RAM ownership differs");
        }
    }
    for (usize index = 0; index < mounts_.size(); ++index)
    {
        if (!mounts_[index].attached())
        {
            continue;
        }
        // The kernel owns this attachment through the descriptor drain.
        const auto& entry = mounts_[index];
        bool declared = shm_mount_.id() == index + 1 && entry.phase == MountPhase::owned_ram
                        && entry.path.view() == "/dev/shm" && entry.ram_root_reference && entry.covered_reference;
        for (const auto& requirement : expected)
        {
            if (requirement.attachment.id_ == index + 1)
            {
                declared = true;
            }
        }
        if (!declared)
        {
            return Status::unsupported("mount inventory has an undeclared attachment");
        }
    }
    return {};
}

Status VirtualFileSystem::mount_snapshot(u32 slot, MountSnapshot& output) const
{
    static_assert(mount_snapshot_capacity == std::tuple_size<decltype(mounts_)>::value + 1);
    if (slot >= mount_snapshot_capacity)
    {
        return Status::invalid_argument("mount snapshot slot exceeds capacity");
    }
    smp::ScopedSpinLock guard(lock_);
    if (operation_active())
    {
        return Status::busy("mount snapshot has an active namespace operation");
    }
    MountSnapshot snapshot{};
    snapshot.generation = 1;
    snapshot.slot = slot;
    for (const auto& entry : mounts_)
    {
        switch (entry.phase)
        {
            case MountPhase::unused:
                break;
            case MountPhase::borrowed:
            case MountPhase::owned:
            case MountPhase::owned_ram:
                ++snapshot.generation;
                break;
            case MountPhase::detached:
                snapshot.generation += 2;
                break;
            default:
                return Status::fault("mount snapshot phase is invalid");
        }
    }
    if (!slot)
    {
        snapshot.state = MountSnapshotState::underlying_ram;
        snapshot.covered = root_mount_id_ != 0;
        snapshot.provider.type = ProviderType::ramfs;
        snapshot.path_length = 1;
        snapshot.path[0] = '/';
    }
    else
    {
        const auto& entry = mounts_[slot - 1];
        switch (entry.phase)
        {
            case MountPhase::unused:
                break;
            case MountPhase::borrowed:
                snapshot.state = MountSnapshotState::borrowed_provider;
                snapshot.provider = entry.provider;
                break;
            case MountPhase::owned:
                snapshot.state = MountSnapshotState::owned_provider;
                snapshot.provider = entry.provider;
                break;
            case MountPhase::owned_ram:
                snapshot.state = MountSnapshotState::owned_ram;
                snapshot.provider.type = ProviderType::ramfs;
                break;
            case MountPhase::detached:
                snapshot.state = MountSnapshotState::detached;
                break;
            default:
                return Status::fault("mount snapshot phase is invalid");
        }
        // A failed borrowed attachment can leave a draft path in an unused slot.
        if (entry.phase != MountPhase::unused)
        {
            if (entry.covered_mount_id >= mount_snapshot_capacity)
            {
                return Status::fault("mount snapshot parent is invalid");
            }
            snapshot.parent_id = static_cast<u32>(entry.covered_mount_id);
            const auto path = entry.path.view();
            if (path.size() >= snapshot.path.size())
            {
                return Status::name_too_long("mount path exceeds snapshot format");
            }
            if (path.empty())
            {
                return Status::fault("mount snapshot path is invalid");
            }
            snapshot.path_length = static_cast<u32>(path.size());
            for (usize index = 0; index < path.size(); ++index)
            {
                snapshot.path[index] = path[index];
            }
        }
    }
    output = snapshot;
    return {};
}

Status VirtualFileSystem::detach(VfsMountHandle mount)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    if (mount.owner_ != this || !mount.id_ || mount.id_ > mounts_.size())
    {
        return Status::bad_descriptor("mount handle is unavailable");
    }
    auto& entry = mounts_[mount.id_ - 1];
    if (entry.phase != MountPhase::owned && entry.phase != MountPhase::owned_ram)
    {
        return Status::bad_descriptor("mount attachment is not owned or is detached");
    }
    {
        smp::ScopedSpinLock guard(lock_);
        if (entry.socket_references)
        {
            return Status::busy("mount attachment has retained socket paths");
        }
    }
    for (const auto& child : mounts_)
    {
        if (child.attached() && child.covered_mount_id == mount.id_)
        {
            return Status::busy("mount attachment has an attached child");
        }
    }
    const bool ram = entry.phase == MountPhase::owned_ram;
    const bool cached = !ram && entry.root->page_cache();
    const mapped::Hold hold(cached);
    if (cached)
    {
        const auto transfer = mapped::flush(entry.root->filesystem_identity(), mapped::Flush::seal);
        if (auto status = preserve_operation(transfer, entry.root->sync()); !status)
        {
            return status;
        }
    }
    Status contents{};
    if (ram)
    {
        contents = retire_ram_tree(*static_cast<RamNode*>(entry.root));
        if (!contents && entry.root->metadata().link_count)
        {
            return contents; // Not removed.
        }
    }
    std::optional<MountedRootReference> root;
    std::optional<PathReference> ram_root;
    std::optional<PathReference> covered;
    {
        smp::ScopedSpinLock guard(lock_);
        if (ram)
        {
            ram_root.emplace(std::move(*entry.ram_root_reference));
        }
        else
        {
            root.emplace(std::move(*entry.root_reference));
        }
        covered.emplace(std::move(*entry.covered_reference));
        entry.root_reference.reset();
        entry.ram_root_reference.reset();
        entry.covered_reference.reset();
        set_mount_phase(entry, MountPhase::detached);
        entry.root = entry.covered = nullptr;
        if (ram)
        {
            --ram_mounts_;
            if (ram_detaches_ != ~usize{0})
            {
                ++ram_detaches_;
            }
        }
    }
    if (!ram)
    {
        notify::Batch{}.detach(this, mount.id_);
    }
    // Removal is permanent even when cleanup fails. Both holds are consumed.
    auto result = preserve_operation(contents, ram ? ram_root->release() : root->release());
    const auto released = preserve_operation(result, covered->release());
    if (!released)
    {
        smp::ScopedSpinLock guard(lock_);
        if (mount_cleanup_failure_)
        {
            mount_cleanup_failure_ = released;
        }
    }
    return released;
}

Status VirtualFileSystem::shutdown_reference_status() const
{
    smp::ScopedSpinLock guard(lock_);
    if (!mount_cleanup_failure_)
    {
        return mount_cleanup_failure_;
    }
    if (operation_active() || socket_path_references_)
    {
        return Status::busy("VFS shutdown retains a namespace operation or socket path");
    }
    for (const auto& wait : operation_waits_)
    {
        if (wait.phase != OperationWaitPhase::unused)
        {
            return Status::busy("VFS shutdown retains an operation waiter");
        }
    }
    smp::ScopedSpinLock pool(ram_pool_);
    for (usize i = 0; i < node_count_; ++i)
    {
        const auto& node = pooled_node(i);
        usize owned{};
        for (const auto& mount : mounts_)
        {
            if (mount.covered_reference && mount.covered_reference->handle().node == &node)
            {
                ++owned;
            }
            if (mount.ram_root_reference && mount.ram_root_reference->handle().node == &node)
            {
                ++owned;
            }
        }
        smp::ScopedSpinLock node_guard(node.lock_);
        if (node.references_ != owned)
        {
            return Status::busy("VFS shutdown retains an external RAM path or node owner");
        }
    }
    return {};
}

Status VirtualFileSystem::create(std::string_view path, NodeType type)
{
    return create({}, path, type, type == NodeType::directory ? 0755u : 0644u, default_uid, default_gid);
}

Status VirtualFileSystem::create(
    const ResolveContext& context,
    std::string_view path,
    NodeType type,
    u32 mode,
    u32 uid,
    u32 gid,
    std::string_view target,
    bool follow_final
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto created = create_unlocked(context, path, type, mode, uid, gid, target, follow_final);
    return created ? created.value().release() : created.status();
}

Result<PathReference> VirtualFileSystem::create_file(
    const ResolveContext& context,
    std::string_view path,
    u32 mode,
    u32 uid,
    u32 gid,
    bool follow_final,
    bool* made,
    ModuleDevice* device
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto created =
        create_unlocked(context, path, NodeType::regular, mode, uid, gid, {}, follow_final, false, made, device);
    if (!created)
    {
        return created.status();
    }
    return std::move(created).value();
}

Status VirtualFileSystem::admit_socket_reference(PathHandle handle) const
{
    smp::ScopedSpinLock guard(lock_);
    if (socket_path_references_ == ~usize{0})
    {
        return Status::overflow("socket path reference count exceeded");
    }
    if (handle.mount_id)
    {
        if (handle.mount_id > mounts_.size() || !mounts_[handle.mount_id - 1].attached())
        {
            return Status::not_found("socket path mount is unavailable");
        }
        if (mounts_[handle.mount_id - 1].socket_references == ~usize{0})
        {
            return Status::overflow("socket mount reference count exceeded");
        }
    }
    return {};
}

void VirtualFileSystem::add_socket_reference(PathHandle handle)
{
    smp::ScopedSpinLock guard(lock_);
    ++socket_path_references_;
    if (handle.mount_id)
    {
        ++mounts_[handle.mount_id - 1].socket_references;
    }
}

Status VirtualFileSystem::release_socket_reference(PathHandle handle)
{
    if (!handle.node)
    {
        return Status::fault("socket path names no node");
    }
    auto* node = ram_node(handle.node);
    {
        smp::ScopedSpinLock guard(lock_);
        if (!socket_path_references_
            || (handle.mount_id
                && (handle.mount_id > mounts_.size() || !mounts_[handle.mount_id - 1].attached()
                    || !mounts_[handle.mount_id - 1].socket_references)))
        {
            return Status::fault("socket path attachment reference is unavailable");
        }
        --socket_path_references_;
        if (handle.mount_id)
        {
            --mounts_[handle.mount_id - 1].socket_references;
        }
    }
    // A RAM socket release is memory-only. A provider's socket inode (ext4)
    // is released like any retained path: the caller holds no VFS or
    // scheduler lock here (release_unix_endpoint releases the binding after
    // it leaves ofd_table, as descriptions release their nodes).
    return node ? node->RamNode::release() : handle.node->release();
}

Result<SocketPathReference> VirtualFileSystem::create_socket(
    const ResolveContext& context,
    std::string_view path,
    u32 mode
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto created = create_unlocked(
        context,
        path,
        NodeType::socket,
        mode,
        context.credentials.uid,
        context.credentials.gid,
        {},
        false,
        true
    );
    if (!created)
    {
        return created.status();
    }
    const auto handle = created.value().handle();
    created.value().handle_ = {};
    return SocketPathReference(*this, handle);
}

Result<SocketPathReference> VirtualFileSystem::resolve_socket(const ResolveContext& context, std::string_view path)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked(context, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    auto& reference = *resolved.value().retained;
    const auto handle = reference.handle();
    auto metadata = handle.node->query_metadata();
    if (!metadata)
    {
        return preserve_operation(Result<SocketPathReference>{metadata.status()}, reference.release());
    }
    auto status = [&]() -> Status
    {
        if (metadata.value().type != NodeType::socket)
        {
            return Status::invalid_argument("pathname is not a socket");
        }
        if (auto allowed = require_access(metadata.value(), context.credentials, access_write); !allowed)
        {
            return allowed;
        }
        return admit_socket_reference(handle);
    }();
    if (!status)
    {
        return preserve_operation(Result<SocketPathReference>{status}, reference.release());
    }
    add_socket_reference(handle);
    reference.handle_ = {};
    return SocketPathReference(*this, handle);
}

Result<PathReference> VirtualFileSystem::create_unlocked(
    const ResolveContext& context,
    std::string_view path,
    NodeType type,
    u32 mode,
    u32 uid,
    u32 gid,
    std::string_view target,
    bool follow_final,
    bool socket_reference,
    bool* made,
    ModuleDevice* device
)
{
    const auto policy = follow_final                  ? FinalComponent::create_target
                        : made                        ? FinalComponent::create_no_follow
                        : type == NodeType::directory ? FinalComponent::create_directory
                                                      : FinalComponent::parent;
    RamNameProbe probe;
    auto result = resolve_unlocked(context, path, policy, device, nullptr, &probe);
    if (!result)
    {
        return result.status();
    }
    if (made)
    {
        *made = !result.value().component().empty();
        if (!*made)
        {
            return std::move(*result.value().retained);
        }
    }
    return with_retained(
        result.value(),
        [&]() -> Result<PathReference>
        {
            const auto& resolved = result.value();
            if (resolved.component().empty())
            {
                return Status::already_exists("node already exists");
            }
            auto* parent = resolved.object.node;
            if (resolved.trailing_slash && type != NodeType::directory)
            {
                // open answers EISDIR; bind, mknod and symlink answer ENOENT.
                return type == NodeType::regular ? Status::is_directory("a trailing slash names a directory")
                                                 : Status::not_found("a trailing slash names a directory");
            }
            auto parent_metadata = parent->query_metadata();
            if (!parent_metadata)
            {
                return parent_metadata.status();
            }
            if (parent_metadata.value().type != NodeType::directory)
            {
                return Status::not_directory("creation parent is not a directory");
            }
            if (!parent_metadata.value().link_count)
            {
                return Status::not_found("creation parent was removed");
            }
            const LookupCaller caller{context.credentials.uid};
            if (!follow_final && !made)
            {
                auto existing = lookup_for_change(parent, resolved.component(), probe);
                if (existing)
                {
                    PathReference held({existing.value(), resolved.object.mount_id});
                    return Status::already_exists("node already exists");
                }
                if (existing.status().code() != StatusCode::not_found)
                {
                    return existing.status();
                }
            }
            if (context.check_search)
            {
                if (auto status =
                        require_access(parent_metadata.value(), context.credentials, access_write | access_execute);
                    !status.ok())
                {
                    return status;
                }
            }
            if (type == NodeType::symlink && target.size() >= path_capacity)
            {
                return Status::name_too_long("symlink target exceeds pathname capacity");
            }
            if (type == NodeType::symlink && (target.empty() || target.find('\0') != std::string_view::npos))
            {
                return Status::invalid_argument("invalid symlink target");
            }
            mode &= mode_permission_mask;
            if (parent_metadata.value().mode & 02000u)
            {
                gid = parent_metadata.value().gid;
                if (type == NodeType::directory)
                {
                    mode |= 02000u;
                }
            }
            if (context.alias && !(context.defer_alias && ram_node(parent)))
            {
                OK_PATH_COUNT(notify_names);
                context.alias->parent = notify::identify(*parent, parent_metadata.value());
                static_cast<void>(context.alias->name.assign(resolved.component()));
            }
            auto* ram_parent = ram_node(parent);
            if (ram_parent)
            {
                if (auto status = ram_component(resolved.component(), "invalid RAM name"); !status)
                {
                    return status;
                }
            }
            if (socket_reference)
            {
                if (auto status = admit_socket_reference(resolved.object); !status)
                {
                    return status;
                }
            }
            if (!ram_parent)
            {
                if (type == NodeType::symlink)
                {
                    if (auto status = parent->create_symlink_checked(resolved.component(), target, uid, gid, context);
                        !status.ok())
                    {
                        return status;
                    }
                    // No node: another CPU may have changed the name since, and
                    // no caller of a symlink creation wants one.
                    return PathReference({});
                }
                // A provider that stores socket inodes (ext4) creates the node; the
                // retained creation reference becomes the binding's reference.
                auto found = parent->create_child_checked(resolved.component(), {type, mode, uid, gid}, context);
                if (!found)
                {
                    return found.status();
                }
                if (!found.value())
                {
                    return Status::io_error("creation provider returned no child");
                }
                PathReference held({found.value(), resolved.object.mount_id});
                if (socket_reference)
                {
                    add_socket_reference(held.handle());
                }
                return held;
            }
            const InitialNodeAttributes initial{type, mode, uid, gid};
            auto* node = allocate_node(resolved.component(), type, false, &initial);
            if (!node)
            {
                return Status::no_space("RAM VFS node pool exhausted");
            }
            // Allocation took the creation reference before anyone could remove the name.
            PathReference held({node, resolved.object.mount_id});
            auto publish = [&]() -> Status
            {
                if (storage_.owner && type == NodeType::regular)
                {
                    auto published = storage_.create(*storage_.owner, resolved.component(), uid, gid);
                    if (!published)
                    {
                        return published.status();
                    }
                    smp::ScopedSpinLock guard(node->lock_);
                    node->backing_ = published.value();
                }
                if (type == NodeType::symlink)
                {
                    if (auto status = node->store_link(target); !status)
                    {
                        return status;
                    }
                }
                auto commit = context;
                commit.probe = &probe;
                return ram_parent->attach_child(*node, {}, commit);
            };
            if (auto status = publish(); !status)
            {
                node->discard();
                return preserve_operation(status, held.release());
            }
            if (socket_reference)
            {
                add_socket_reference(held.handle());
            }
            return held;
        }
    );
}

Status VirtualFileSystem::import_archive_directory(std::string_view path, u32 mode)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    if ((mode & ~boot_archive_directory_mode_mask) || path.size() < 2 || path.size() >= path_capacity
        || path.front() != '/' || path.back() == '/' || path.find("//") != std::string_view::npos
        || path.find('\0') != std::string_view::npos)
    {
        return Status::invalid_argument("invalid archive directory path or permissions");
    }
    usize validation_cursor = 0;
    std::string_view segment;
    while (next_segment(path, validation_cursor, segment))
    {
        if (auto status = ram_component(segment, "invalid archive directory component"); !status)
        {
            return status;
        }
    }

    auto inspect = [&](RamNode* node) -> Result<Metadata>
    {
        if (!node || node->owner_ != this)
        {
            return Status::denied("archive directory requires owned RAM");
        }
        for (const auto& mount : mounts_)
        {
            if (mount.attached() && mount.covered_mount_id == 0 && mount.covered == node)
            {
                return Status::denied("archive directory path is mounted");
            }
        }
        const auto metadata = node->metadata();
        if (metadata.type != NodeType::directory)
        {
            return Status::not_directory("archive directory collides with another node type");
        }
        if (!metadata.link_count || metadata.uid != default_uid || metadata.gid != default_gid)
        {
            return Status::denied("archive directory requires live root ownership");
        }
        return metadata;
    };
    if (auto root = inspect(root_); !root)
    {
        return root.status();
    }
    if (auto status = root_->retain(); !status)
    {
        return status;
    }
    std::optional<PathReference> held;
    held.emplace(PathReference({root_, 0}));
    auto* parent = root_;
    auto import = [&]() -> Status
    {
        usize cursor = 0;
        while (next_segment(path, cursor, segment))
        {
            const bool final = cursor == path.size();
            // Walk only this pool, so no mount/provider/symlink callback can
            // turn the trusted import into a general namespace mutation.
            auto found = parent->lookup_child_retained(segment);
            if (!found)
            {
                if (found.status().code() != StatusCode::not_found)
                {
                    return found.status();
                }
                if (!final)
                {
                    return Status::not_found("archive directory parent is absent");
                }
                auto* node = allocate_node(segment, NodeType::directory);
                if (!node)
                {
                    return Status::no_space("RAM VFS node pool exhausted");
                }
                auto status = node->chmod(mode);
                if (status.ok())
                {
                    status = node->chown(default_uid, default_gid);
                }
                if (status.ok())
                {
                    status = parent->attach_child(*node);
                }
                if (!status.ok())
                {
                    node->discard();
                }
                return status;
            }
            PathReference child({found.value(), 0});
            auto* node = ram_node(found.value());
            auto metadata = inspect(node);
            if (!metadata)
            {
                return preserve_operation(metadata.status(), child.release());
            }
            if (final)
            {
                const auto status = metadata.value().mode == mode_for(NodeType::directory, mode)
                                        ? Status::success()
                                        : Status::already_exists("archive directory mode collision");
                return preserve_operation(status, child.release());
            }
            if (auto status = transfer_retained(held, std::move(child)); !status)
            {
                return status;
            }
            parent = node;
        }
        return Status::invalid_argument("archive directory has no final component");
    };
    auto result = import();
    auto cleanup = held->release();
    return preserve_operation(result, cleanup);
}

Status VirtualFileSystem::create_readonly_file(
    std::string_view path,
    std::span<const std::byte> data,
    u32 mode,
    bool replace
)
{
    OperationGuard operation(*this, nullptr, OperationMode::exclusive);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::parent);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Status
        {
            const auto leaf = resolved.value().component();
            auto* parent = resolved.value().object.node;
            if (leaf.empty())
            {
                return Status::not_found("archive parent path not found");
            }
            auto* ram_parent = ram_node(parent);
            if (!ram_parent)
            {
                return Status::denied("archive requires RAM backing");
            }
            if (auto* existing = parent->lookup(leaf); existing != nullptr)
            {
                if (!replace || existing->metadata().type != NodeType::regular)
                {
                    return Status::already_exists("archive path already exists");
                }
                auto* node = static_cast<RamNode*>(existing);
                if (node->references_ || node->metadata_.link_count != 1)
                {
                    return Status::busy("archive replacement requires an unshared closed inode");
                }
                auto* old_buffer = node->writable_storage();
                auto status = node->configure_readonly(leaf, data, mode);
                if (status.ok())
                {
                    smp::ScopedSpinLock pool(ram_pool_);
                    release_file_buffer(old_buffer);
                }
                return status;
            }
            auto* node = allocate_node(leaf, NodeType::regular, true);
            if (!node)
            {
                return Status::no_space("RAM VFS node pool exhausted");
            }
            auto status = node->configure_readonly(leaf, data, mode);
            if (status.ok())
            {
                status = ram_parent->attach_child(*node);
            }
            if (!status.ok())
            {
                node->discard();
            }
            return status;
        }
    );
}

namespace
{
Result<NodeType> retained_type(Node& node)
{
    if (node.ram_node())
    {
        return static_cast<RamNode&>(node).type();
    }
    auto metadata = node.query_metadata();
    return metadata ? Result<NodeType>{metadata.value().type} : Result<NodeType>{metadata.status()};
}
} // namespace

Status VirtualFileSystem::link(std::string_view oldpath, std::string_view newpath)
{
    return link({}, oldpath, {}, newpath);
}

Status VirtualFileSystem::link(
    const ResolveContext& source_context,
    std::string_view oldpath,
    const ResolveContext& target_context,
    std::string_view newpath,
    FinalComponent policy
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto source_walk = source_context;
    source_walk.for_change = true;
    // For linkat(AT_EMPTY_PATH) the caller pins the open description
    // across this operation. Never re-resolve its potentially renamed path.
    auto source = [&]() -> Result<Resolution>
    {
        if (!oldpath.empty() || !source_walk.start.node)
        {
            return resolve_unlocked(source_walk, oldpath, policy);
        }
        auto held = PathReference::retain(source_walk.start);
        if (!held)
        {
            return held.status();
        }
        return Resolution{.object = source_walk.start, .retained = std::move(held.value())};
    }();
    if (!source)
    {
        return source.status();
    }
    return with_retained(
        source.value(),
        [&]() -> Status
        {
            auto type = retained_type(*source.value().object.node);
            if (!type)
            {
                return type.status();
            }
            if (type.value() == NodeType::directory)
            {
                return Status::permission("directories cannot be hard linked");
            }
            auto target = resolve_unlocked(target_context, newpath, FinalComponent::parent);
            if (!target)
            {
                return target.status();
            }
            return with_retained(
                target.value(),
                [&]() -> Status
                {
                    const auto destination = target.value().object;
                    if (source.value().object.mount_id != destination.mount_id
                        || source.value().object.node->filesystem_identity() != destination.node->filesystem_identity())
                    {
                        return Status::cross_device("hard link crosses mounts");
                    }
                    if (auto status = parent_access(target_context, destination); !status.ok())
                    {
                        return status;
                    }
                    const LookupCaller caller{target_context.credentials.uid};
                    if (ram_node(destination.node) && !target.value().trailing_slash)
                    {
                        return destination.node
                            ->link_checked(target.value().component(), *source.value().object.node, target_context);
                    }
                    RamNameProbe unused;
                    auto existing = lookup_for_change(destination.node, target.value().component(), unused);
                    if (existing)
                    {
                        PathReference held({existing.value(), destination.mount_id});
                        return Status::already_exists("hard link destination already exists");
                    }
                    if (target.value().trailing_slash || existing.status().code() != StatusCode::not_found)
                    {
                        return existing.status();
                    }
                    return destination.node
                        ->link_checked(target.value().component(), *source.value().object.node, target_context);
                }
            );
        }
    );
}

Status VirtualFileSystem::rename(std::string_view oldpath, std::string_view newpath)
{
    return rename({}, oldpath, {}, newpath);
}

Status VirtualFileSystem::rename(
    const ResolveContext& source_context,
    std::string_view oldpath,
    const ResolveContext& target_context,
    std::string_view newpath,
    bool no_replace
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    return retry_name(
        [&](bool& changed)
        { return rename_unlocked(source_context, oldpath, target_context, newpath, no_replace, changed); }
    );
}

Status VirtualFileSystem::rename_unlocked(
    const ResolveContext& source_context,
    std::string_view oldpath,
    const ResolveContext& target_context,
    std::string_view newpath,
    bool no_replace,
    bool& changed
)
{
    const auto split = oldpath.rfind('/') + 1;
    const auto source_leaf = oldpath.substr(split);
    const bool shared = split == newpath.rfind('/') + 1 && oldpath.substr(0, split) == newpath.substr(0, split)
                        && valid_component(source_leaf) && valid_component(newpath.substr(split))
                        && newpath.size() < path_capacity && oldpath.size() < path_capacity
                        && source_context.root == target_context.root && source_context.start == target_context.start
                        && source_context.check_search == target_context.check_search
                        && source_context.credentials.uid == target_context.credentials.uid
                        && source_context.credentials.gid == target_context.credentials.gid;
    // Symlink expansion must fit with the longer suffix, too.
    auto from = resolve_unlocked(
        source_context,
        shared && newpath.size() > oldpath.size() ? newpath : oldpath,
        FinalComponent::rename_parent
    );
    if (!from)
    {
        return from.status();
    }
    return with_retained(
        from.value(),
        [&]() -> Status
        {
            auto move = [&](PathHandle new_parent, std::string_view target_leaf, bool trailing) -> Status
            {
                const auto old_parent = from.value().object;
                const auto old_leaf = shared ? source_leaf : from.value().component();
                const LookupCaller caller{source_context.credentials.uid};
                RamNameProbe source_probe, target_probe;
                auto source_found = lookup_for_change(old_parent.node, old_leaf, source_probe);
                if (!source_found)
                {
                    return source_found.status();
                }
                PathReference source_hold({source_found.value(), old_parent.mount_id});
                return with_reference(
                    source_hold,
                    [&]() -> Status
                    {
                        const LookupCaller caller{target_context.credentials.uid};
                        auto target_found = lookup_for_change(new_parent.node, target_leaf, target_probe);
                        if (!target_found && target_found.status().code() != StatusCode::not_found)
                        {
                            return target_found.status();
                        }
                        std::optional<PathReference> target_hold;
                        if (target_found)
                        {
                            target_hold.emplace(PathReference({target_found.value(), new_parent.mount_id}));
                        }
                        auto operation = [&]() -> Status
                        {
                            auto* source = source_found.value();
                            auto* target = target_found ? target_found.value() : nullptr;
                            auto type = retained_type(*source);
                            if (!type)
                            {
                                return type.status();
                            }
                            if (old_parent.mount_id != new_parent.mount_id
                                || old_parent.node->filesystem_identity() != new_parent.node->filesystem_identity())
                            {
                                return Status::cross_device("rename crosses mounts");
                            }
                            // Without a target rename_checked confirms that the name is still
                            // free. A name taken since then retries, and is refused here.
                            if (target && no_replace)
                            {
                                return Status::already_exists("rename destination exists");
                            }
                            if (type.value() != NodeType::directory && (from.value().trailing_slash || trailing))
                            {
                                return Status::not_directory("file rename path has a trailing slash");
                            }
                            if (auto status = parent_access(source_context, old_parent, source); !status.ok())
                            {
                                return status;
                            }
                            if (auto status = parent_access(target_context, new_parent, target); !status.ok())
                            {
                                return status;
                            }
                            auto source_protected = protects_mount(*source);
                            if (!source_protected)
                            {
                                return source_protected.status();
                            }
                            if (source_protected.value())
                            {
                                return Status::busy("rename of a mount point or its ancestor is unavailable");
                            }
                            if (target)
                            {
                                auto target_protected = protects_mount(*target);
                                if (!target_protected)
                                {
                                    return target_protected.status();
                                }
                                if (target_protected.value())
                                {
                                    return Status::busy("rename of a mount point or its ancestor is unavailable");
                                }
                            }
                            auto from_check = source_context;
                            auto to_check = target_context;
                            from_check.probe = &source_probe;
                            to_check.probe = &target_probe;
                            auto moved = old_parent.node->rename_checked(
                                old_leaf,
                                *new_parent.node,
                                target_leaf,
                                {*source, target, from_check, to_check}
                            );
                            changed = moved && !moved.value();
                            return moved.status();
                        };
                        auto status = operation();
                        if (target_hold)
                        {
                            status = preserve_operation(status, target_hold->release());
                        }
                        return status;
                    }
                );
            };
            if (shared)
            {
                return move(from.value().object, newpath.substr(split), false);
            }
            auto to = resolve_unlocked(
                target_context,
                newpath,
                no_replace ? FinalComponent::parent : FinalComponent::rename_parent
            );
            if (!to)
            {
                return to.status();
            }
            return with_retained(
                to.value(),
                [&] { return move(to.value().object, to.value().component(), to.value().trailing_slash); }
            );
        }
    );
}

Status VirtualFileSystem::unlink(std::string_view path)
{
    return remove({}, path, false);
}

Status VirtualFileSystem::rmdir(std::string_view path)
{
    return remove({}, path, true);
}

Status VirtualFileSystem::remove(const ResolveContext& context, std::string_view path, bool directory)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    return retry_name([&](bool& changed) { return remove_unlocked(context, path, directory, changed); });
}

Status VirtualFileSystem::remove_unlocked(
    const ResolveContext& context,
    std::string_view path,
    bool directory,
    bool& changed
)
{
    auto result =
        resolve_unlocked(context, path, directory ? FinalComponent::rmdir_parent : FinalComponent::unlink_parent);
    if (!result)
    {
        return result.status();
    }
    return with_retained(
        result.value(),
        [&]() -> Status
        {
            auto& resolved = result.value();
            auto* parent = resolved.object.node;
            const LookupCaller caller{context.credentials.uid};
            RamNameProbe probe;
            auto found = lookup_for_change(parent, resolved.component(), probe);
            if (!found)
            {
                return found.status();
            }
            PathReference victim_hold({found.value(), resolved.object.mount_id});
            return with_reference(
                victim_hold,
                [&]() -> Status
                {
                    auto* node = found.value();
                    auto type = retained_type(*node);
                    if (!type)
                    {
                        return type.status();
                    }
                    if (auto status = parent_access(context, resolved.object, node); !status.ok())
                    {
                        return status;
                    }
                    if (resolved.trailing_slash && type.value() != NodeType::directory)
                    {
                        return Status::not_directory("trailing slash requires a directory");
                    }
                    if (directory != (type.value() == NodeType::directory))
                    {
                        return directory ? Status::not_directory("path is not a directory")
                                         : Status::is_directory("cannot unlink directory");
                    }
                    auto protected_mount = protects_mount(*node);
                    if (!protected_mount)
                    {
                        return protected_mount.status();
                    }
                    if (protected_mount.value())
                    {
                        return Status::busy("directory is a mount point");
                    }
                    if (auto* ram_parent = ram_node(parent))
                    {
                        auto commit = context;
                        commit.probe = &probe;
                        auto detached = ram_parent->detach_child(resolved.component(), *node, commit);
                        changed = detached && !detached.value();
                        return detached.status();
                    }
                    if (directory)
                    {
                        // The first page decides emptiness for directories of any size.
                        auto listing = node->list_from(0, DirectoryReadIntent::inspection);
                        if (!listing)
                        {
                            return listing.status();
                        }
                        if (listing.value().count)
                        {
                            return Status::not_empty("directory is not empty");
                        }
                    }
                    RemovalCheck check{*node};
                    auto status = parent->remove_checked(resolved.component(), directory, context, &check);
                    changed = check.changed;
                    return status;
                }
            );
        }
    );
}

Status VirtualFileSystem::chmod(std::string_view path, u32 mode)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Status
        {
            auto* node = resolved.value().object.node;
            return node->chmod(mode);
        }
    );
}

Status VirtualFileSystem::chown(std::string_view path, u32 uid, u32 gid)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Status
        {
            auto* node = resolved.value().object.node;
            return node->chown(uid, gid);
        }
    );
}

Status VirtualFileSystem::write_file(std::string_view path, std::span<const std::byte> data)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Status
        {
            auto* node = resolved.value().object.node;
            if (auto status = node->truncate(0); !status.ok())
            {
                return status;
            }
            return node->write(0, data);
        }
    );
}

Result<FileBuffer> VirtualFileSystem::read_file(std::string_view path)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Result<FileBuffer>
        {
            auto* node = resolved.value().object.node;
            auto metadata = node->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            return node->read(0, metadata.value().size);
        }
    );
}

Result<DirectoryListing> VirtualFileSystem::list(std::string_view path)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto resolved = resolve_unlocked({}, path, FinalComponent::follow);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Result<DirectoryListing>
        {
            auto* node = resolved.value().object.node;
            // The first page (directory_listing_capacity entries): rescue and boot
            // callers list small directories; getdents pages through list_from.
            return node->list_from(0);
        }
    );
}

Result<Metadata> VirtualFileSystem::stat(std::string_view path)
{
    return stat_at({}, path, FinalComponent::follow);
}

Result<Metadata> VirtualFileSystem::stat_at(
    const ResolveContext& context,
    std::string_view path,
    FinalComponent policy,
    usize* mount_id
)
{
    if (policy != FinalComponent::follow && policy != FinalComponent::no_follow)
    {
        return Status::invalid_argument("invalid stat policy");
    }
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    return stat_unlocked(context, path, policy, mount_id);
}

Result<Metadata> VirtualFileSystem::stat_unlocked(
    const ResolveContext& context,
    std::string_view path,
    FinalComponent policy,
    usize* mount_id
)
{
    std::optional<Metadata> snapshot;
    auto resolved = resolve_unlocked(context, path, policy, nullptr, &snapshot);
    if (!resolved)
    {
        return resolved.status();
    }
    return with_retained(
        resolved.value(),
        [&]() -> Result<Metadata>
        {
            auto* node = resolved.value().object.node;
            auto metadata = snapshot ? Result<Metadata>{*snapshot} : node->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            complete_metadata(*node, metadata.value());
            if (mount_id)
            {
                *mount_id = resolved.value().object.mount_id;
            }
            return metadata;
        }
    );
}

void VirtualFileSystem::complete_metadata(const Node& node, Metadata& metadata) const
{
    metadata.attributes.device = {};
    metadata.attributes.valid &= ~static_cast<u32>(Attribute::device);
    if (auto device = identities_.find(node.filesystem_identity()); device)
    {
        metadata.attributes.device = device.value();
        metadata.attributes.mark(Attribute::device);
    }
}

Status VirtualFileSystem::attach_terminal_namespace(TerminalNamespace& terminals)
{
    smp::ScopedSpinLock guard(lock_);
    if (terminals_ && terminals_ != &terminals)
    {
        return Status::busy("VFS already has a terminal namespace");
    }
    terminals_ = &terminals;
    return Status::success();
}

TerminalNamespace* VirtualFileSystem::terminal_namespace() const
{
    smp::ScopedSpinLock guard(lock_);
    return terminals_;
}

Result<FilesystemDevice> VirtualFileSystem::filesystem_device(const void* identity) const
{
    smp::ScopedSpinLock guard(lock_);
    return identities_.find(identity);
}

Result<Metadata> VirtualFileSystem::query_metadata(Node& node) const
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    auto metadata = node.query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    complete_metadata(node, metadata.value());
    return metadata;
}

Node* VirtualFileSystem::lookup(std::string_view path, usize* mount_id)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return nullptr;
    }
    return lookup_unlocked(path, mount_id);
}

Result<PathString> VirtualFileSystem::directory_path(Node& directory, usize mount_id)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    if (mount_id != automatic_mount_id)
    {
        if (auto status = validate_mount_id(mount_id); !status)
        {
            return status;
        }
    }
    auto metadata = directory.query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != NodeType::directory)
    {
        return Status::not_directory("node is not a directory");
    }
    auto from_root = [&](Node& root, std::string_view prefix, usize expected_mount) -> Result<PathString>
    {
        auto relative = directory.directory_path(root);
        if (!relative)
        {
            return relative.status();
        }
        PathString path;
        if (prefix != "/")
        {
            if (auto status = path.assign(prefix); !status)
            {
                return status;
            }
        }
        if (auto status = path.append(relative.value().view()); !status)
        {
            return status;
        }
        if (path.empty())
        {
            static_cast<void>(path.assign("/"));
        }
        // A newer mount can cover this root or one of its descendants.
        auto actual = resolve_unlocked({}, path.view(), FinalComponent::follow);
        if (!actual)
        {
            return actual.status();
        }
        return with_retained(
            actual.value(),
            [&]() -> Result<PathString>
            {
                if (actual.value().object.node != &directory || actual.value().object.mount_id != expected_mount)
                {
                    return Status::not_found("directory is covered or unreachable");
                }
                return std::move(path);
            }
        );
    };
    if (mount_id != automatic_mount_id)
    {
        if (mount_id == 0)
        {
            return from_root(*root_, "/", 0);
        }
        const auto& mount = mounts_[mount_id - 1];
        return from_root(*mount.root, mount.path.view(), mount_id);
    }
    auto result = from_root(*root_, "/", 0);
    if (result)
    {
        return result;
    }
    if (result.status().code() != StatusCode::not_found && result.status().code() != StatusCode::unsupported)
    {
        return result.status();
    }
    for (usize i = 0; i < mounts_.size(); ++i)
    {
        if (const auto& mount = mounts_[i]; mount.attached())
        {
            auto candidate = from_root(*mount.root, mount.path.view(), i + 1);
            if (candidate)
            {
                return candidate;
            }
            if (candidate.status().code() != StatusCode::not_found
                && candidate.status().code() != StatusCode::unsupported)
            {
                return candidate.status();
            }
        }
    }
    return result.status().code() == StatusCode::unsupported
               ? Status::not_found("directory is not reachable in the namespace")
               : std::move(result);
}

// The namespace gate keeps these summaries stable for a whole walk.
void VirtualFileSystem::set_mount_phase(Mount& entry, MountPhase phase)
{
    static_assert(std::tuple_size_v<decltype(mounts_)> <= 32);
    const usize index = &entry - mounts_.data();
    const auto bit = 1u << index;
    entry.phase = phase;
    if (entry.attached())
    {
        attached_ |= bit;
        if (entry.path.view() == "/")
        {
            root_mount_id_ = index + 1;
        }
    }
    else
    {
        attached_ &= ~bit;
        if (root_mount_id_ == index + 1)
        {
            root_mount_id_ = 0;
        }
    }
}

PathHandle VirtualFileSystem::root_handle() const
{
    return {root_mount_id_ ? mounts_[root_mount_id_ - 1].root : root_, root_mount_id_};
}

Status VirtualFileSystem::validate_mount_id(usize mount_id) const
{
    if (mount_id && (mount_id > mounts_.size() || !mounts_[mount_id - 1].attached()))
    {
        return Status::not_found("directory mount is unavailable");
    }
    return {};
}

Result<PathReference> VirtualFileSystem::parent_reference(PathHandle directory, PathHandle root)
{
    if (auto status = validate_mount_id(directory.mount_id); !status)
    {
        return status;
    }
    if (auto status = validate_mount_id(root.mount_id); !status)
    {
        return status;
    }
    if (!directory.node || !root.node)
    {
        return Status::not_found("directory root is unavailable");
    }
    if (directory == root)
    {
        if (auto status = directory.node->retain(); !status)
        {
            return status;
        }
        return PathReference(directory);
    }
    if (directory.mount_id)
    {
        const auto& mount = mounts_[directory.mount_id - 1];
        if (directory.node == mount.root)
        {
            return parent_reference({mount.covered, mount.covered_mount_id}, root);
        }
    }
    auto parent = directory.node->lookup_child_retained("..");
    if (!parent)
    {
        return parent.status();
    }
    return PathReference({parent.value(), directory.mount_id});
}

void VirtualFileSystem::name_directory(PathHandle directory, notify::Alias& alias)
{
    if (OperationGuard operation(*this); operation && directory.node)
    {
        name_directory_unlocked(directory, alias);
    }
}

// A walk that ends in "." or ".." has no final component. The directory's own
// entry serves, looked up only while somebody could be watching the parent.
void VirtualFileSystem::name_directory_unlocked(PathHandle directory, notify::Alias& alias)
{
    if (!notify::watches.load(std::memory_order_acquire) || !validate_mount_id(directory.mount_id)
        || directory.node == (directory.mount_id ? mounts_[directory.mount_id - 1].root : root_))
    {
        return;
    }
    // Another move between the two questions makes them disagree.
    for (usize attempt = 0; attempt < 4; ++attempt)
    {
        auto parent = directory.node->lookup_child_retained("..");
        if (!parent)
        {
            return;
        }
        const PathReference held({parent.value(), directory.mount_id});
        const auto metadata = parent.value()->query_metadata();
        if (!metadata)
        {
            return;
        }
        const auto key = notify::identify(*parent.value(), metadata.value());
        const auto changes = notify::change_count(key).load();
        const auto path = directory.node->directory_path(*parent.value());
        if (path && path.value().view().starts_with('/') && path.value().view().rfind('/') == 0)
        {
            if (alias.name.assign(path.value().view().substr(1)))
            {
                alias.parent = key;
                alias.changes = changes;
            }
            return;
        }
    }
}

Result<Node*> VirtualFileSystem::lookup_for_change(Node* parent, std::string_view name, RamNameProbe& probe)
{
    if (auto* ram = ram_node(parent))
    {
        return ram->lookup_retained<true>(name, true, nullptr, nullptr, nullptr, &probe);
    }
    return parent->lookup_child_retained(name);
}

Result<VirtualFileSystem::Resolution> VirtualFileSystem::resolve_unlocked(
    const ResolveContext& context,
    std::string_view path,
    FinalComponent policy,
    ModuleDevice* device,
    std::optional<Metadata>* snapshot,
    RamNameProbe* probe
)
{
    const LookupCaller caller{context.credentials.uid};
    OK_PATH_COUNT(walks);
    if (path.empty())
    {
        return Status::not_found("empty pathname");
    }
    if (path.find('\0') != std::string_view::npos)
    {
        return Status::invalid_argument("pathname contains a null byte");
    }
    // Validate even an unused context side before touching any supplied pointer.
    if (auto status = validate_mount_id(context.root.mount_id); !status)
    {
        return status;
    }
    if (auto status = validate_mount_id(context.start.mount_id); !status)
    {
        return status;
    }
    if (path.size() >= path_capacity)
    {
        return Status::name_too_long("pathname exceeds capacity");
    }
    auto pending = path;
    PathString storage;
    const auto root = context.root.node ? context.root : root_handle();
    auto current = path.front() == '/' || !context.start.node ? root : context.start;
    if (!current.node)
    {
        return Status::not_found("pathname root unavailable");
    }
    // The namespace owns its built-in root for the entire operation.
    std::optional<PathReference> current_hold;
    if (current.node != root_)
    {
        if (auto status = current.node->retain(); !status)
        {
            return status;
        }
        current_hold.emplace(PathReference(current));
    }
    usize cursor = 0, expansions = 0;
    const auto missing = [&](std::string_view leaf, bool trailing) -> Result<Resolution>
    {
        if (!current_hold)
        {
            if (auto status = current.node->retain(); !status)
            {
                return status;
            }
            current_hold.emplace(PathReference(current));
        }
        Resolution result{.object = current, .trailing_slash = trailing, .retained = std::move(current_hold)};
        if (!expansions)
        {
            result.leaf = leaf;
        }
        else
        {
            OK_PATH_COUNT(leaf_copies);
            if (auto status = result.expanded_leaf.assign(leaf); !status)
            {
                return status;
            }
        }
        return result;
    };
    std::string_view segment;
    while (next_segment(pending, cursor, segment))
    {
        smp::rcu_checkpoint();
        if (!current.node)
        {
            return Status::not_directory("path component has no node");
        }
        OK_PATH_COUNT(searches);
        // Keep the exact suffix for symlink expansion and its capacity check.
        const usize suffix = cursor;
        while (cursor < pending.size() && pending[cursor] == '/')
        {
            OK_PATH_COUNT(separators);
            ++cursor;
        }
        const bool final = cursor == pending.size();
        const bool trailing = final && suffix != cursor;
        const bool parent_only =
            final
            && (names_parent(policy)
                || (policy == FinalComponent::create_directory && segment != "." && segment != ".."));
        auto* ram = ram_node(current.node);
        const ResolveContext* search = nullptr;
#if !defined(OK_RAM_DIRECTORY_INDEX)
        // The locked lookup can check the directory in the same hold.
        if (ram && !parent_only && segment != "." && segment != ".." && segment.size() < name_capacity)
        {
            search = &context;
        }
#endif
        notify::Key parent_key{}, node_key{};
        if (!search)
        {
            auto parent_metadata = current.node->query_metadata();
            if (!parent_metadata)
            {
                return parent_metadata.status();
            }
            if (parent_metadata.value().type != NodeType::directory)
            {
                return Status::not_directory("path component is not a directory");
            }
            if (context.check_search)
            {
                if (auto status = require_access(parent_metadata.value(), context.credentials, access_execute); !status)
                {
                    return status;
                }
            }
            if (final && !parent_only && context.alias)
            {
                parent_key = ram ? notify::Key{this, parent_metadata.value().attributes.inode}
                                 : notify::identify(*current.node, parent_metadata.value());
            }
        }
        if (parent_only)
        {
            if (segment.size() >= name_capacity)
            {
                return Status::name_too_long("pathname component exceeds capacity");
            }
            if (segment == "." || segment == "..")
            {
                return special_name(policy, segment);
            }
            if (!valid_component(segment))
            {
                return Status::invalid_argument("invalid final pathname component");
            }
            return missing(segment, trailing);
        }
        if (segment == ".")
        {
            continue;
        }
        if (segment == "..")
        {
            auto parent = parent_reference(current, root);
            if (!parent)
            {
                return parent.status();
            }
            auto next = parent.value().handle();
            if (auto status = transfer_retained(current_hold, std::move(parent).value()); !status)
            {
                return status;
            }
            current = next;
            continue;
        }
        if (segment.size() >= name_capacity)
        {
            return Status::name_too_long("pathname component exceeds capacity");
        }
        if (!search && final && context.alias)
        {
            // Before the lookup: a later move or removal counts up.
            context.alias->changes = notify::change_count(parent_key).load();
        }
        const bool changing = context.for_change || names_parent(policy) || policy == FinalComponent::create_directory
                              || policy == FinalComponent::create_target;
        NodeType type{};
        auto* parent = final && context.alias ? &parent_key : nullptr;
        auto found = !ram ? current.node->lookup_child_retained(segment)
                     : changing
                         ? ram->lookup_retained<true>(segment, final, &type, search, parent, final ? probe : nullptr)
                         : ram->lookup_retained<false>(segment, final, &type, search, parent);
        if (!found)
        {
            if (found.status().code() != StatusCode::not_found)
            {
                return found.status();
            }
            if (final && (policy == FinalComponent::create_target || policy == FinalComponent::create_no_follow))
            {
                return missing(segment, trailing);
            }
            return Status::not_found("pathname component not found");
        }
        auto* node = found.value();
        PathReference found_hold({node, current.mount_id});
        if (final && device)
        {
            *device = node->module_device();
        }
        // A retained RAM node keeps its type. Other providers can fail validation.
        usize size{};
        const bool follow_link =
            (!final || trailing || policy == FinalComponent::follow || policy == FinalComponent::create_target);
        if (!ram || (type == NodeType::symlink && follow_link))
        {
            auto metadata = node->query_metadata();
            if (!metadata)
            {
                return metadata.status();
            }
            type = metadata.value().type;
            size = metadata.value().size;
            if (final && snapshot && type != NodeType::symlink && node->reuse_lookup_metadata())
            {
                *snapshot = metadata.value();
            }
            if (final && context.alias)
            {
                node_key = notify::identify(*node, metadata.value());
            }
        }
        if (type == NodeType::symlink && policy == FinalComponent::no_symlinks)
        {
            return Status::too_many_symlinks("mount path must not contain a symlink");
        }
        if (type == NodeType::symlink && follow_link)
        {
            if (++expansions > 40)
            {
                return Status::too_many_symlinks("symlink traversal limit exceeded");
            }
            if (!size)
            {
                return Status::not_found("empty symlink target");
            }
            if (size >= path_capacity)
            {
                return Status::name_too_long("symlink target exceeds pathname capacity");
            }
            const auto rest = pending.substr(suffix);
            if (rest.size() >= path_capacity - size)
            {
                return Status::name_too_long("expanded pathname exceeds capacity");
            }
            PathString expanded;
            auto bytes = expanded.resize_for_write(size);
            if (!bytes)
            {
                return bytes.status();
            }
            auto read = node->read_link(bytes.value());
            if (!read)
            {
                return read.status();
            }
            if (read.value() != size)
            {
                return Status::io_error("incomplete symlink target");
            }
            const auto target = expanded.view();
            if (target.find('\0') != std::string_view::npos)
            {
                return Status::invalid_argument("symlink target contains a null byte");
            }
            const bool absolute = target.front() == '/';
            if (auto status = expanded.append(rest); !status)
            {
                return status;
            }
            if (auto status = found_hold.release(); !status)
            {
                return status;
            }
            if (absolute)
            {
                if (auto status = root.node->retain(); !status)
                {
                    return status;
                }
                if (auto status = transfer_retained(current_hold, PathReference(root)); !status)
                {
                    return status;
                }
                current = root;
            }
            OK_PATH_COUNT(path_copies);
            storage = std::move(expanded);
            pending = storage.view();
            cursor = 0;
            continue;
        }
        if (final && context.alias)
        {
            context.alias->directory = type == NodeType::directory;
            context.alias->parent = parent_key;
            if (ram && context.defer_alias && node->name() == segment)
            {
                context.alias->original = static_cast<RamNode*>(node);
            }
            else
            {
                if (ram)
                {
                    const auto* child = static_cast<RamNode*>(node);
                    node_key = notify::identify(*child, child->metadata_);
                }
                context.alias->self = node_key;
                OK_PATH_COUNT(notify_names);
                static_cast<void>(context.alias->name.assign(segment));
            }
        }
        if (auto status = transfer_retained(current_hold, std::move(found_hold)); !status)
        {
            return status;
        }
        current.node = node;
        for (auto mask = attached_; mask; mask &= mask - 1)
        {
            OK_PATH_COUNT(mount_slots);
            const usize i = lowest_bit(mask);
            if (mounts_[i].covered == current.node && mounts_[i].covered_mount_id == current.mount_id)
            {
                if (auto status = mounts_[i].root->retain(); !status)
                {
                    return status;
                }
                OK_PATH_COUNT(crossings);
                auto mounted = PathHandle{mounts_[i].root, i + 1};
                if (auto status = transfer_retained(current_hold, PathReference(mounted)); !status)
                {
                    return status;
                }
                current = mounted;
                if (snapshot)
                {
                    snapshot->reset();
                }
                if (final && context.alias)
                {
                    context.alias->reset();
                }
                break;
            }
        }
    }
    if (names_parent(policy))
    {
        return special_name(policy, "/");
    }
    if (pending.back() == '/')
    {
        auto metadata = snapshot && *snapshot ? Result<Metadata>{**snapshot} : current.node->query_metadata();
        if (!metadata)
        {
            return metadata.status();
        }
        if (metadata.value().type != NodeType::directory)
        {
            return Status::not_directory("trailing slash requires a directory");
        }
    }
    if (!current_hold)
    {
        if (auto status = current.node->retain(); !status)
        {
            return status;
        }
        current_hold.emplace(PathReference(current));
    }
    if (context.alias && !context.alias->original && context.alias->name.empty())
    {
        name_directory_unlocked(current, *context.alias);
    }
    return Resolution{.object = current, .retained = std::move(current_hold)};
}

Result<PathReference> VirtualFileSystem::resolve(
    const ResolveContext& context,
    std::string_view path,
    FinalComponent policy,
    ModuleDevice* device
)
{
    OperationGuard operation(*this);
    if (!operation)
    {
        return operation.status();
    }
    if (device)
    {
        *device = {};
    }
    auto resolved = resolve_unlocked(context, path, policy, device);
    if (!resolved)
    {
        return resolved.status();
    }
    if (!resolved.value().retained)
    {
        return Status::fault("resolved pathname has no retained node");
    }
    return std::move(*resolved.value().retained);
}

Node* VirtualFileSystem::lookup_unlocked(std::string_view path, usize* mount_id)
{
    auto result = resolve_unlocked({}, path, FinalComponent::follow);
    if (!result)
    {
        return nullptr;
    }
    auto* node = result.value().object.node;
    auto exposure = node->expose_borrowed_identity();
    auto cleanup = result.value().retained->release();
    if (!exposure || !cleanup)
    {
        return nullptr;
    }
    if (mount_id)
    {
        *mount_id = result.value().object.mount_id;
    }
    return node;
}

Status VirtualFileSystem::parent_access(const ResolveContext& context, PathHandle parent, Node* victim)
{
    if (auto* directory = ram_node(parent.node))
    {
        smp::ScopedSpinLock guard(directory->lock_);
        if (!(context.check_search && victim && (directory->metadata_.mode & 01000u) && context.credentials.uid
              && context.credentials.uid != directory->metadata_.uid))
        {
            return entry_access(context, directory->metadata_);
        }
    }
    auto queried = parent.node->query_metadata();
    if (!queried)
    {
        return queried.status();
    }
    const auto& metadata = queried.value();
    if (auto status = entry_access(context, metadata); !status)
    {
        return status;
    }
    if (context.check_search && victim && (metadata.mode & 01000u) && context.credentials.uid
        && context.credentials.uid != metadata.uid)
    {
        auto victim_metadata = victim->query_metadata();
        return victim_metadata ? entry_access(context, metadata, &victim_metadata.value()) : victim_metadata.status();
    }
    return Status::success();
}

Result<bool> VirtualFileSystem::protects_mount(Node& node)
{
    if (!attached_)
    {
        return false;
    }
    // Mount roots, covered nodes and their ancestors are directories.
    if (auto* ram = ram_node(&node))
    {
        if (ram->type() != NodeType::directory)
        {
            return false;
        }
    }
    OK_PATH_COUNT(sweeps);
    const auto* provider = node.filesystem_identity();
    for (const auto& mount : mounts_)
    {
        if (!mount.attached())
        {
            continue;
        }
        if (mount.root == &node || mount.covered == &node)
        {
            return true;
        }
        // Each outer mount has its own entry. Stay in the covering directory's filesystem.
        const auto* owner = mount.covered->filesystem_identity();
        if (provider && owner && provider != owner)
        {
            continue;
        }
        auto current = PathHandle{mount.covered, mount.covered_mount_id};
        const PathHandle root{current.mount_id ? mounts_[current.mount_id - 1].root : root_, current.mount_id};
        if (auto status = current.node->retain(); !status)
        {
            return status;
        }
        std::optional<PathReference> current_hold;
        current_hold.emplace(PathReference(current));
        auto operation = [&]() -> Result<bool>
        {
            for (usize depth = 0; depth < max_ram_nodes; ++depth)
            {
                if (current.node == &node)
                {
                    return true;
                }
                auto parent = parent_reference(current, root);
                if (!parent)
                {
                    return parent.status();
                }
                if (parent.value().handle() == current)
                {
                    if (auto status = parent.value().release(); !status)
                    {
                        return status;
                    }
                    break;
                }
                auto next = parent.value().handle();
                if (auto status = transfer_retained(current_hold, std::move(parent).value()); !status)
                {
                    return status;
                }
                current = next;
            }
            return false;
        };
        auto operation_result = operation();
        auto cleanup = current_hold->release();
        auto checked = preserve_operation(std::move(operation_result), cleanup);
        if (!checked)
        {
            return checked.status();
        }
        if (checked.value())
        {
            return true;
        }
    }
    return false;
}

RamNode* VirtualFileSystem::allocate_node(
    std::string_view name,
    NodeType type,
    bool readonly,
    const InitialNodeAttributes* initial
)
{
    for (;;)
    {
        usize seen{};
        if (auto* node = take_node_locked(name, type, readonly, seen, initial); node || !seen || !grow_nodes(seen))
        {
            return node;
        }
    }
}

// One more page of nodes than the `seen` ones, all in use. True when there are
// more now, whoever added them. The page is taken before the pool lock, a leaf.
bool VirtualFileSystem::grow_nodes(usize seen)
{
    auto* page = storage_.owner && seen < max_ram_nodes ? storage_.take_page(*storage_.owner) : nullptr;
    bool grown{};
    {
        smp::ScopedSpinLock pool(ram_pool_);
        grown = node_count_ != seen;
        if (!grown && page)
        {
            const usize index = (seen - built_in_ram_nodes) / nodes_per_page;
            auto* nodes = static_cast<RamNode*>(page);
            for (usize i = 0; i < nodes_per_page; ++i)
            {
                std::construct_at(nodes + i);
            }
            node_pages_[index] = nodes;
            node_count_ += nodes_per_page < max_ram_nodes - node_count_ ? nodes_per_page : max_ram_nodes - node_count_;
            return true;
        }
    }
    if (page)
    {
        storage_.return_page(*storage_.owner, page);
    }
    return grown;
}

RamNode* VirtualFileSystem::take_node_locked(
    std::string_view name,
    NodeType type,
    bool readonly,
    usize& seen,
    const InitialNodeAttributes* initial
)
{
    RamDirectoryIndex::Retirement retired;
    // The node and file-buffer pools (ram_pool_, a leaf; node locks nest inside).
    smp::ScopedSpinLock pool(ram_pool_);
    const bool backed = storage_.owner && type == NodeType::regular;
    const auto start = root_ ? ram_reuse_hint.load(std::memory_order_relaxed) : 0;
    for (usize n = 0; n < node_count_; ++n)
    {
        const auto index = (start + n) % node_count_;
        auto& node = pooled_node(index);
        OK_PATH_COUNT(nodes);
        const bool needs_buffer = !readonly && !backed && (type == NodeType::regular || type == NodeType::device);
        FileBuffer* reserved{};
        if (needs_buffer && !node.data_)
        {
            // Standalone buffer reclamation may lock another node. The pool keeps this slot free.
            if (!node.reusable())
            {
                continue;
            }
            reserved = allocate_file_buffer(type);
            if (!reserved)
            {
                return nullptr;
            }
        }
        smp::ScopedSpinLock guard(node.lock_);
        if (node.borrowed_identity_exposed_ || (node.used_ && (node.metadata_.link_count || node.references_)))
        {
            release_file_buffer(reserved);
            continue;
        }
        auto identity = inode_sequence_.next();
        if (!identity)
        {
            release_file_buffer(reserved);
            return nullptr;
        }
        auto* buffer = reserved ? reserved : node.data_;
        node.data_ = nullptr;
        if (!needs_buffer)
        {
            release_file_buffer(buffer);
            buffer = nullptr;
        }
        if (node.metadata_.type == NodeType::directory)
        {
            retired.invalidate(node);
            node.index_threshold_ = RamNode::initial_index_threshold;
        }
        node.owner_ = this;
        if (!node.configure_locked(name, type, buffer).ok())
        {
            release_file_buffer(buffer);
            return nullptr;
        }
        node.pool_index_ = static_cast<u16>(index);
        if (initial)
        {
            node.metadata_.mode = mode_for(type, initial->mode);
            node.metadata_.uid = initial->uid;
            node.metadata_.gid = initial->gid;
            OK_PATH_COUNT(ram_retains);
            node.references_ = 1;
        }
        // The next new node looks behind this one first, not from the start.
        ram_reuse_hint.store(index + 1, std::memory_order_relaxed);
        node.metadata_.attributes.inode = identity.value();
        node.metadata_.attributes.mark(Attribute::inode);
        return &node;
    }
    seen = node_count_;
    return nullptr;
}

FileBuffer* VirtualFileSystem::allocate_file_buffer(NodeType type)
{
    if (type == NodeType::directory || type == NodeType::socket || type == NodeType::fifo)
    {
        return nullptr;
    }
    for (usize i = 0; i < file_buffers_.size(); ++i)
    {
        OK_PATH_COUNT(buffers);
        if (!file_buffer_used_[i])
        {
            file_buffer_used_[i] = true;
            return &file_buffers_[i];
        }
    }
    // A reusable directory slot may precede an unlinked file slot. Reclaim
    // closed file storage independently so inode order cannot cause false ENOSPC.
    for (usize i = 0; i < node_count_; ++i)
    {
        auto& node = pooled_node(i);
        if (node.data_ && node.reusable())
        {
            auto* buffer = node.data_;
            node.data_ = nullptr;
            return buffer; // Its pool slot remains allocated to the new inode.
        }
    }
    return nullptr;
}

void VirtualFileSystem::release_file_buffer(FileBuffer* buffer)
{
    if (buffer == nullptr)
    {
        return;
    }
    for (usize i = 0; i < file_buffers_.size(); ++i)
    {
        if (&file_buffers_[i] == buffer)
        {
            file_buffer_used_[i] = false;
            return;
        }
    }
}

Node* VirtualFileSystem::parent_for(std::string_view path, FixedString<name_capacity>& leaf, usize* mount_id)
{
    auto result = resolve_unlocked({}, path, FinalComponent::parent);
    if (!result)
    {
        return nullptr;
    }
    static_cast<void>(leaf.assign(result.value().component()));
    auto* parent = result.value().object.node;
    auto exposure = parent->expose_borrowed_identity();
    auto cleanup = result.value().retained->release();
    if (!exposure || !cleanup)
    {
        return nullptr;
    }
    if (mount_id)
    {
        *mount_id = result.value().object.mount_id;
    }
    return parent;
}

bool VirtualFileSystem::next_segment(std::string_view path, usize& cursor, std::string_view& segment)
{
    while (cursor < path.size() && path[cursor] == '/')
    {
        OK_PATH_COUNT(separators);
        ++cursor;
    }
    if (cursor >= path.size())
    {
        return false;
    }
    const usize start = cursor;
    while (cursor < path.size() && path[cursor] != '/')
    {
        ++cursor;
    }
    segment = path.substr(start, cursor - start);
    return true;
}

} // namespace ok::fs
