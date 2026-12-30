// Included by vm.cpp. The provider gate is inside mapped_file, so descriptor
// I/O cannot race a fill, a size change or a write-back snapshot.
namespace
{
namespace disk
{
struct File;

struct Page
{
    File* file{};
    usize offset{};
    memory::PhysicalFrame frame{};
    Page* next{};
    Page* dirty_next{};
    u16 aliases{};
    bool dirty{}, selected{};
};

struct File
{
    fs::Node* node{};
    usize size{};
    Page* pages{};
    Page* dirty{};
    Page* tail{};
    Page* through{};
    Status error{};
    u16 aliases{};
    bool pending{};
    bool retry_reclaim{};
};

struct Owner
{
    sched::ProcessResources* process{};
    u16 count{}, next{};
};

struct Alias
{
    Owner* owner{};
    uptr address{};
    Page* page{};
    u16 next{}, previous{}, free_next{};
};

// Frame storage is charged separately, against the native user quota.
constinit std::array<File, 64> files{};
constinit std::array<Page, 1024> frames{};
constexpr usize aliases_per_process = 1024;
constinit std::array<Owner, sched::max_processes> owners{};
constinit std::array<Alias, 4097> aliases{}; // Zero ends a list.
constinit std::array<u16, 256> owner_heads{};
constinit u16 used_owners{}, free_owner{}, used_aliases{}, free_alias{};

u16& owner_head(const sched::ProcessResources* process)
{
    const auto key = reinterpret_cast<uptr>(process);
    return owner_heads[((key >> 6) ^ (key >> 14)) % owner_heads.size()];
}

constinit smp::FineLock<smp::LockRank::page_cache> lock{};
using Guard = decltype(lock)::Guard;
constinit std::atomic<bool> pending{};

void post_drain()
{
    pending.store(true, std::memory_order_release);
    smp::return_work[0].post();
}

// One writer under mapped_file. Keep the gather buffer off the entry stack.
constexpr usize run_pages = 8, background_pages = 32;
constinit std::array<std::byte, run_pages * hw::page_size> gathered{};
constinit File* writing{};
constinit usize accepted{};
constinit usize next_file{};

File* find(const fs::Node& node)
{
    for (auto& file : files)
    {
        if (file.node == &node)
        {
            return &file;
        }
    }
    return nullptr;
}

Page* lookup(File& file, usize offset)
{
    for (auto* page = file.pages; page && page->offset <= offset; page = page->next)
    {
        if (page->offset == offset)
        {
            return page;
        }
    }
    return nullptr;
}

std::byte* bytes(Page& page)
{
    return reinterpret_cast<std::byte*>(page.frame.address);
}

// Only the mapped_file holder changes the index. The spin lock protects
// alias links and dirty queues against mm-only retirement and write faults.
Result<u16> attach(Page& page, sched::ProcessResources& owner, uptr address)
{
    const Guard guard(lock);
    auto& head = owner_head(&owner);
    u16 id = head;
    while (id && owners[id - 1].process != &owner)
    {
        id = owners[id - 1].next;
    }
    if ((id && owners[id - 1].count >= aliases_per_process) || (!id && !free_owner && used_owners == owners.size()))
    {
        return Status::no_memory("process file mapping alias limit reached");
    }
    if (!free_alias && used_aliases == aliases.size() - 1)
    {
        return Status::no_memory("file mapping alias table full");
    }
    if (!id)
    {
        id = free_owner ? std::exchange(free_owner, owners[free_owner - 1].next) : ++used_owners;
        owners[id - 1] = {&owner, 0, head};
        head = id;
    }
    auto& account = owners[id - 1];
    const auto slot = free_alias ? std::exchange(free_alias, aliases[free_alias].free_next) : ++used_aliases;
    ++account.count;
    ++page.file->aliases;
    aliases[slot] = {&account, address, &page, page.aliases};
    if (page.aliases)
    {
        aliases[page.aliases].previous = slot;
    }
    page.aliases = slot;
    return slot;
}

Status inherit(sched::ProcessResources& child, const hw::PageMapping& page, memory::PhysicalFrame frame)
{
    if (auto status = page_pool.retain_shared(frame); !status)
    {
        return status;
    }
    auto slot = attach(*aliases[page.shm_slot].page, child, page.virtual_address);
    if (!slot)
    {
        static_cast<void>(page_pool.release_reference(frame));
        return slot.status();
    }
    auto copy = page;
    copy.shm_slot = slot.value();
    settle_access(copy, intended_access(page), false);
    auto status = child.native_pages.push_back(copy, frame);
    if (!status)
    {
        detach(copy.shm_slot);
        static_cast<void>(page_pool.release_reference(frame));
    }
    return status;
}

void detach(u16 slot)
{
    const Guard guard(lock);
    auto& alias = aliases[slot];
    auto& page = *alias.page;
    auto& link = alias.previous ? aliases[alias.previous].next : page.aliases;
    if (link != slot)
    {
        runtime_failure = Status::fault("lost file mapping alias");
        return;
    }
    link = alias.next;
    if (alias.next)
    {
        aliases[alias.next].previous = alias.previous;
    }
    if (!--alias.owner->count)
    {
        const auto id = static_cast<u16>(alias.owner - owners.data() + 1);
        auto* owner_link = &owner_head(alias.owner->process);
        while (*owner_link && *owner_link != id)
        {
            owner_link = &owners[*owner_link - 1].next;
        }
        if (!*owner_link)
        {
            runtime_failure = Status::fault("lost file mapping owner");
            return;
        }
        *owner_link = alias.owner->next;
        *alias.owner = {nullptr, 0, free_owner};
        free_owner = id;
    }
    // A concurrent walk may already have taken this link. Preserve next until reuse.
    alias.owner = nullptr;
    alias.free_next = free_alias;
    free_alias = slot;
    --page.file->aliases;
    page.file->through = nullptr;
    page.file->pending = true;
    post_drain();
}

void mark(Page& page)
{
    const Guard guard(lock);
    if (!page.dirty)
    {
        page.dirty = true;
        auto& file = *page.file;
        page.dirty_next = nullptr;
        (file.tail ? file.tail->dirty_next : file.dirty) = &page;
        file.tail = &page;
    }
}

// The record under mm owns this link through the translation update.
void mark_alias(u16 slot)
{
    mark(*aliases[slot].page);
}

// Both mapped_file and shm_gate held: no new mmap or fork can reuse a
// removed link. Revalidate the address under mm after a concurrent unmap.
Status protect(Page& page)
{
    u16 slot{};
    {
        const Guard guard(lock);
        slot = page.aliases;
    }
    while (slot)
    {
        sched::ProcessResources* process{};
        uptr address{};
        const auto current = slot;
        {
            const Guard guard(lock);
            const auto& alias = aliases[slot];
            slot = alias.next;
            if (!alias.owner)
            {
                continue;
            }
            process = alias.owner->process;
            address = alias.address;
        }
        auto& owner = *process;
        const sched::AddressSpaceGate::Hold hold(owner.mm);
        auto& pages = owner.native_pages;
        const auto i = record_at(pages, address);
        if (i == pages.size() || pages[i].virtual_address != address || !ordinary(pages[i])
            || pages[i].shm_slot != current || (pages[i].shm & shm_revoked))
        {
            continue;
        }
        auto& record = pages[i];
        if (!(record.flags & hw::page_write))
        {
            continue;
        }
        const auto old = record;
        settle_access(record, intended_access(old), false);
        if (auto status = hw::remap(owner.native_space, record); !status)
        {
            record = old;
            return status;
        }
        owner.mm.translations_changed();
    }
    return {};
}

void record_failure(Status& result, Status status)
{
    // A device failure must still stop shutdown after a space refusal.
    if (result || (fs::mapped::can_drop(result) && !fs::mapped::can_drop(status)))
    {
        result = status;
    }
}

void writeback(Page* first, usize length, Status& result)
{
    auto& file = *first->file;
    usize done{};
    while (done < length)
    {
        writing = &file;
        accepted = 0;
        const auto status = file.node->write(first->offset, {gathered.data() + done, length - done});
        writing = nullptr;
        if (status)
        {
            return;
        }
        record_failure(result, status);
        // A short write left an accepted prefix. Retry the failed page
        // later, but give the following overwrites a chance even on ENOSPC.
        if (accepted == length - done)
        {
            // The final checkpoint failed after copying the whole run.
            for (; done < length; done += hw::page_size)
            {
                mark(*first);
                first = first->next;
            }
            return;
        }
        done += accepted;
        for (usize skip = 0; skip < accepted; skip += hw::page_size)
        {
            first = first->next;
        }
        mark(*first);
        first = first->next;
        done += hw::page_size;
    }
}

// No alias is left, so no store can queue a page meanwhile.
void drop_dirty(File& file)
{
    while (file.dirty)
    {
        auto& page = *file.dirty;
        file.dirty = page.dirty_next;
        page.dirty = false;
        page.dirty_next = nullptr;
    }
    file.tail = file.through = nullptr;
    file.error = {};
}

void discard_unlinked(File& file)
{
    {
        const Guard guard(lock);
        if (file.aliases || (!file.dirty && file.error))
        {
            return;
        }
    }
    // An open can precede the last unlink. Count references after seeing zero links.
    const auto metadata = file.node->query_metadata();
    if (!metadata || metadata.value().link_count || !fs::mapped::provider->sole_reference(*file.node))
    {
        return;
    }
    drop_dirty(file);
}

using fs::mapped::Flush;

Page* take_dirty(File& file, usize* budget)
{
    const Guard guard(lock);
    auto* batch = file.dirty;
    if (!budget)
    {
        file.dirty = file.tail = file.through = nullptr;
        return batch;
    }
    // A pass ends at its original tail. Failures and new stores go behind it.
    if (!file.through)
    {
        file.through = file.tail;
    }
    while (file.dirty)
    {
        auto* current = file.dirty;
        file.dirty = current->dirty_next;
        --*budget;
        if (current == file.through)
        {
            file.through = nullptr;
            current->dirty_next = nullptr;
            if (!file.dirty)
            {
                file.tail = nullptr;
            }
            break;
        }
        if (!*budget)
        {
            current->dirty_next = nullptr;
            file.pending = true;
            post_drain();
            break;
        }
    }
    return batch;
}

Status flush_file(File& file, Flush mode, bool targeted = false, usize* budget = nullptr)
{
    // A failed page may have lost its last name since retirement.
    const bool retry = file.retry_reclaim || !file.error;
    if (retry)
    {
        discard_unlinked(file);
    }
    auto* batch = take_dirty(file, budget);
    // The index is in offset order even when faults arrived out of order.
    for (auto* page = batch; page; page = page->dirty_next)
    {
        page->selected = true;
    }
    Status result{};
    auto* page = batch ? file.pages : nullptr;
    while (page)
    {
        if (!page->selected)
        {
            page = page->next;
            continue;
        }
        auto* first = page;
        usize length{};
        {
            const ShmGate::Guard mappings(shm_gate);
            while (page && page->selected && length < gathered.size() && page->offset - first->offset == length)
            {
                auto& current = *page;
                page = page->next;
                {
                    const Guard guard(lock);
                    current.selected = current.dirty = false;
                }
                if (current.offset >= file.size)
                {
                    break;
                }
                if (auto status = mappings.status() ? protect(current) : mappings.status(); !status)
                {
                    mark(current);
                    record_failure(result, status);
                    break;
                }
                const usize left = file.size - current.offset;
                const usize count = left < hw::page_size ? left : hw::page_size;
                bulk::read_shared(gathered.data() + length, bytes(current), count);
                length += count;
            }
        }
        writeback(first, length, result);
    }
    if (!targeted && !result && file.error)
    {
        file.error = result;
    }
    if (!result && !retry)
    {
        discard_unlinked(file);
    }
    if (targeted)
    {
        const auto saved = std::exchange(file.error, Status{});
        return saved ? result : saved;
    }
    return mode == Flush::background ? Status{} : result;
}

Status reclaim(File& file, bool seal = false)
{
    file.retry_reclaim = false;
    auto** link = &file.pages;
    while (*link)
    {
        auto& page = **link;
        const Guard guard(lock);
        if (!page.aliases && page.dirty)
        {
            file.retry_reclaim = true;
        }
        else if (!page.aliases)
        {
            auto pins = page_pool.pin_count(page.frame);
            if (pins && !pins.value() && page_pool.release_reference(page.frame))
            {
                *link = page.next;
                page = {};
                continue;
            }
            file.pending = true;
            post_drain();
        }
        link = &page.next;
    }
    if (!file.pages)
    {
        if (!seal && !file.error)
        {
            // Keep the error with its node without pinning clean frames.
            file.retry_reclaim = true;
            return {};
        }
        auto* node = file.node;
        file = {};
        return node->release();
    }
    return {};
}

bool drain_allowed()
{
    return !smp::kernel_lock.owned_by_current_cpu() && !signal_gate.owned_by_current_cpu()
           && !smp::housekeeping.owned_by_current_cpu();
}

void drain(const void* filesystem)
{
    usize budget = drain_allowed() ? background_pages : 0;
    const auto start = next_file;
    for (usize i = 0; i < files.size(); ++i)
    {
        const auto index = (start + i) % files.size();
        auto& file = files[index];
        if (!file.node || (filesystem && file.node->filesystem_identity() != filesystem))
        {
            continue;
        }
        {
            const Guard guard(lock);
            if (!budget)
            {
                // A periodic pass also covers live mappings without a detach.
                if (file.pending || (filesystem && file.dirty))
                {
                    file.pending = true;
                    post_drain();
                }
                continue;
            }
            if (!filesystem && !file.pending)
            {
                continue;
            }
            file.pending = false;
        }
        static_cast<void>(flush_file(file, Flush::background, false, &budget));
        static_cast<void>(reclaim(file));
        next_file = (index + 1) % files.size();
    }
}

Status flush(const void* filesystem, Flush mode, const fs::Node* target)
{
    if (mode == Flush::background)
    {
        drain(filesystem);
        return {};
    }
    Status result{};
    for (auto& file : files)
    {
        if (!file.node || (target && file.node != target) || file.node->filesystem_identity() != filesystem)
        {
            continue;
        }
        if (auto status = flush_file(file, mode, target != nullptr); !status && result)
        {
            result = status;
        }
        if (file.retry_reclaim || mode == Flush::seal)
        {
            if (auto status = reclaim(file, mode == Flush::seal); !status && result)
            {
                result = status;
            }
        }
        if (mode == Flush::seal && file.node && result)
        {
            result = Status::busy("live file mapping prevents clean seal");
        }
    }
    return result;
}

Status sync_node(fs::Node& node)
{
    // Concurrent unmap can make the last alias reclaimable inside sync.
    if (auto status = node.retain(); !status)
    {
        return status;
    }
    const auto result = node.sync();
    const auto released = node.release();
    return result ? released : result;
}

void report_lost(const File& file, u32 inode, const Status& status)
{
    usize count{};
    for (const auto* page = file.dirty; page; page = page->dirty_next)
    {
        const auto left = page->offset < file.size ? file.size - page->offset : 0;
        count += left < hw::page_size ? left : hw::page_size;
    }
    emit_line("OK_STORAGE_LOST file=\"");
    // One line, whatever the name holds.
    for (const char value : file.node->name())
    {
        const char shown = value == '"' ? '\'' : (value > 0 && value < ' ') || value == 0x7f ? ' ' : value;
        emit({&shown, 1});
    }
    emit("\" inode=");
    emit_number(inode);
    emit(" bytes=");
    emit_number(count);
    emit(" reason=");
    emit(status.message());
    emit("\n");
}

void overlay(const fs::Node& node, usize offset, std::span<std::byte> data)
{
    auto* file = find(node);
    if (!file)
    {
        return;
    }
    for (usize i = 0; i < data.size();)
    {
        const usize within = (offset + i) % hw::page_size;
        auto* page = lookup(*file, offset + i - within);
        const usize length = data.size() - i < hw::page_size - within ? data.size() - i : hw::page_size - within;
        if (page)
        {
            bulk::read_shared(data.data() + i, bytes(*page) + within, length);
        }
        i += length;
    }
}

void resized(fs::Node& node, usize size)
{
    auto* file = find(node);
    if (!file || size == file->size)
    {
        return;
    }
    const usize start = size < file->size ? size : file->size;
    if (size < file->size)
    {
        // Revoked pages cannot be dirtied again until growth. A stale
        // dirty entry would allocate a hole if growth came before sync.
        const Guard guard(lock);
        auto** link = &file->dirty;
        file->tail = file->through = nullptr;
        while (*link)
        {
            auto& page = **link;
            if (page.offset >= size)
            {
                *link = page.dirty_next;
                page.dirty = false;
                page.dirty_next = nullptr;
            }
            else
            {
                file->tail = &page;
                link = &page.dirty_next;
            }
        }
    }
    for (auto* page = file->pages; page; page = page->next)
    {
        if (page->offset <= start && start - page->offset < hw::page_size)
        {
            const auto within = start - page->offset;
            bulk::zero_shared(bytes(*page) + within, hw::page_size - within);
        }
        else if (size < file->size && page->offset > start)
        {
            bulk::zero_shared(bytes(*page), hw::page_size);
        }
    }
    file->size = size;
}

// The provider reports each completed chunk, which may span pages, even on a short write.
void written(fs::Node& node, usize offset, std::span<const std::byte> data)
{
    auto* file = find(node);
    if (!file || data.empty())
    {
        return;
    }
    // A new fault may already have changed any frame in the run.
    if (file == writing)
    {
        accepted += data.size();
        return;
    }
    if (offset + data.size() > file->size)
    {
        resized(node, offset + data.size());
    }
    // The frames of one file lie anywhere in memory: never copy past one.
    while (!data.empty())
    {
        const usize within = offset % hw::page_size;
        const usize length = data.size() < hw::page_size - within ? data.size() : hw::page_size - within;
        if (auto* page = lookup(*file, offset - within); page)
        {
            bulk::write_shared(bytes(*page) + within, data.data(), length);
        }
        offset += length;
        data = data.subspan(length);
    }
}

Status revoke(sched::ProcessResources& owner, const File& file, usize size)
{
    const sched::AddressSpaceGate::Hold hold(owner.mm);
    auto& pages = owner.native_pages;
    Pages candidate;
    for (usize i = 0; i < pages.size(); ++i)
    {
        const auto& record = pages[i];
        if (!ordinary(record) || (record.shm & shm_revoked))
        {
            continue;
        }
        const auto& page = *aliases[record.shm_slot].page;
        if (page.file != &file || page.offset < size)
        {
            continue;
        }
        if (candidate.empty())
        {
            auto cloned = Pages::clone(pages, page_pool);
            if (!cloned)
            {
                return cloned.status();
            }
            candidate = std::move(cloned.value());
        }
        auto& copy = candidate[i];
        copy.shm |= shm_revoked | intended_access(record);
        copy.flags = copy.copy_on_write = 0;
    }
    if (candidate.empty())
    {
        return {};
    }
    if (auto status = hw::update_space(owner.native_space, pages.view(), candidate.view()); !status)
    {
        return status;
    }
    pages.swap(candidate);
    owner.mm.translations_changed();
    return {};
}

Status shrink(fs::Node& node, usize size)
{
    auto* file = find(node);
    if (!file || size >= file->size)
    {
        return {};
    }
    const ShmGate::Guard mappings(shm_gate);
    if (!mappings.status())
    {
        return mappings.status();
    }
    std::array<sched::ProcessResources*, owners.size()> affected{};
    for (auto* page = file->pages; page; page = page->next)
    {
        if (page->offset >= size)
        {
            const Guard guard(lock);
            for (auto slot = page->aliases; slot; slot = aliases[slot].next)
            {
                const auto* owner = aliases[slot].owner;
                affected[owner - owners.data()] = owner->process;
            }
        }
    }
    // Until the provider succeeds, faults can restore the old contents.
    for (auto* owner : affected)
    {
        if (owner)
        {
            if (auto status = revoke(*owner, *file, size); !status)
            {
                return status;
            }
        }
    }
    for (auto* page = file->pages; page; page = page->next)
    {
        if (page->offset < size)
        {
            continue;
        }
        auto pins = page_pool.pin_count(page->frame);
        if (!pins || pins.value())
        {
            return Status::busy("mapped file page pinned during shrink");
        }
    }
    return {};
}

constexpr fs::mapped::Operations
    operations{overlay, written, shrink, resized, flush, [](const fs::Node& node) { return find(node) != nullptr; }};

Result<File*> open(fs::Node& node)
{
    if (auto* file = find(node))
    {
        return file;
    }
    auto metadata = node.query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != fs::NodeType::regular)
    {
        return Status::unsupported("mapping requires a regular file");
    }
    File* slot = nullptr;
    for (auto& file : files)
    {
        if (!file.node)
        {
            slot = &file;
            break;
        }
    }
    // A saved error of a file that nobody has open may not hold the table.
    for (auto& file : files)
    {
        if (slot)
        {
            break;
        }
        if (!file.pages && fs::mapped::provider->sole_reference(*file.node))
        {
            static_cast<void>(reclaim(file, true));
            slot = &file;
        }
    }
    if (!slot)
    {
        return Status::no_memory("mapped file table full");
    }
    if (auto status = node.retain(); !status)
    {
        return status;
    }
    fs::mapped::operations = &operations;
    slot->node = &node;
    slot->size = metadata.value().size;
    slot->pending = true;
    post_drain();
    return slot;
}

Result<Page*> obtain(File& file, usize offset)
{
    auto** link = &file.pages;
    while (*link && (*link)->offset < offset)
    {
        link = &(*link)->next;
    }
    if (*link && (*link)->offset == offset)
    {
        return *link;
    }
    for (auto& page : frames)
    {
        if (page.file)
        {
            continue;
        }
        auto frame = page_pool.allocate_frame();
        if (!frame)
        {
            return frame.status();
        }
        auto status = page_pool.mark_shared(frame.value());
        usize copied{};
        while (status && copied < hw::page_size && offset < file.size && copied < file.size - offset)
        {
            auto* out = reinterpret_cast<std::byte*>(frame.value().address + copied);
            auto read = file.node->read_chunk(offset + copied, {out, hw::page_size - copied});
            if (!read || !read.value() || read.value() > hw::page_size - copied)
            {
                status = read ? Status::io_error("short mapped file fill") : read.status();
                break;
            }
            copied += read.value();
        }
        if (!status)
        {
            static_cast<void>(page_pool.release_reference(frame.value()));
            return status;
        }
        bulk::fill(reinterpret_cast<void*>(frame.value().address + copied), 0, hw::page_size - copied);
        // An alias or page-table allocation can still fail.
        {
            const Guard guard(lock);
            file.pending = true;
            post_drain();
        }
        page = {&file, offset, frame.value(), *link};
        *link = &page;
        return &page;
    }
    return Status::no_memory("mapped file frame limit reached");
}
} // namespace disk
} // namespace

#ifdef OK_ENABLE_TEST_POINTS
Status check_mapped_dirty_queue()
{
    // Two aliases queue one page. A shrink to zero discards both pages.
    disk::File file{};
    disk::Page first{&file}, second{&file, hw::page_size};
    file.pages = &first;
    first.next = &second;
    disk::mark(first);
    disk::mark(second);
    disk::mark(first);
    if (file.dirty != &first || first.dirty_next != &second || second.dirty_next)
    {
        return Status::fault("mapped file dirty queue lost page identity");
    }
    if (!disk::flush_file(file, fs::mapped::Flush::sync) || file.dirty || first.dirty || second.dirty)
    {
        return Status::fault("mapped file dirty queue retained truncated pages");
    }
    return {};
}
#endif

bool mapped_files_pending()
{
    return disk::pending.load(std::memory_order_acquire);
}

void drain_mapped_files()
{
    if (!mapped_files_pending() || !disk::drain_allowed())
    {
        return;
    }
    const fs::mapped::Hold hold;
    disk::pending.store(false, std::memory_order_relaxed);
    disk::drain(nullptr);
}

Status shutdown_mapped_files(bool& data_lost)
{
    sysv_shutdown();
    const fs::mapped::Hold hold;
    // Final orphan releases can supply blocks to earlier files in the table.
    for (auto& file : disk::files)
    {
        if (file.node && !file.aliases)
        {
            disk::discard_unlinked(file);
            if (auto status = disk::reclaim(file, true); !status)
            {
                return status;
            }
        }
    }
    for (auto& file : disk::files)
    {
        if (!file.node)
        {
            continue;
        }
        // Only the last transfer and its barrier matter now.
        file.error = {};
        file.retry_reclaim = true;
        const auto status = disk::sync_node(*file.node);
        if (!status && (!fs::mapped::can_drop(status) || !file.dirty))
        {
            return status;
        }
        // A mapping that outlived userland keeps its pages for the leak check.
        if (!file.node || file.aliases)
        {
            continue;
        }
        if (!status)
        {
            auto inode = fs::mapped::provider->data_lost(*file.node);
            if (!inode)
            {
                return inode.status();
            }
            disk::report_lost(file, inode.value(), status);
            disk::drop_dirty(file);
            data_lost = true;
        }
        if (auto released = disk::reclaim(file, true); !released)
        {
            return released;
        }
    }
    disk::pending.store(false, std::memory_order_release);
    return {};
}

Status native_msync(sched::ProcessResources& caller, uptr address, usize length, uptr flags)
{
    auto& resources = caller.vm();
    if (address % hw::page_size || (flags & ~uptr{7}) || (flags & 5) == 5)
    {
        return Status::invalid_argument("invalid msync range or flags");
    }
    if (!length)
    {
        return {};
    }
    auto rounded = native_page_length(length);
    if (!rounded || !valid_native_range(address, rounded.value()))
    {
        return Status::no_memory("msync range outside address space");
    }
    const fs::mapped::Hold hold;
    std::array<bool, disk::files.size()> selected{};
    {
        const sched::AddressSpaceGate::Hold mm(resources.mm);
        const auto& pages = resources.native_pages;
        const uptr end = address + rounded.value();
        const usize first = record_at(pages, address), last = record_at(pages, end);
        if ((last - first) * hw::page_size + resources.memory.unbacked_bytes(address, end) != rounded.value())
        {
            return Status::no_memory("msync has an unmapped page");
        }
        for (usize index = first; index < last; ++index)
        {
            if (ordinary(pages[index]))
            {
                const auto* file = disk::aliases[pages[index].shm_slot].page->file;
                selected[file - disk::files.data()] = true;
            }
        }
    }
    Status result{};
    for (usize i = 0; i < selected.size(); ++i)
    {
        if (selected[i] && disk::files[i].node)
        {
            if (auto status = disk::sync_node(*disk::files[i].node); !status && result)
            {
                result = status;
            }
        }
    }
    return result;
}
