#include "ok/memory/module_memory.hpp"

#include <atomic>

namespace ok::memory
{
namespace
{
void zero(uptr address, usize size)
{
    __builtin_memset(reinterpret_cast<void*>(address), 0, size);
}

[[nodiscard]] u16 owner_tag(usize slot)
{
    return static_cast<u16>(slot + 1);
}
} // namespace

Status ModuleMemory::bind(FrameAllocator& frames, SlabAllocator* objects, uptr direct_offset)
{
    if (!frames.initialized())
    {
        return Status::not_initialized("module memory needs an initialized frame allocator");
    }
    for (usize slot = 0; slot < accounts_.size(); ++slot)
    {
        if (!clean(slot))
        {
            return Status::busy("module memory is rebound while a module holds memory");
        }
    }
    frames_ = &frames;
    objects_ = objects != nullptr && objects->initialized() ? objects : nullptr;
    direct_offset_ = direct_offset;
    page_limit_ = frames.total_frames() / 2 ? frames.total_frames() / 2 : 1;
    heap_limit_ = objects_ != nullptr ? objects_->page_account().limit() * frames.page_size() : 0;
    for (auto& account : accounts_)
    {
        static_cast<void>(account.heap.set_limit(heap_limit_));
        static_cast<void>(account.pages.set_limit(page_limit_));
    }
    return Status::success();
}

Status ModuleMemory::valid_slot(usize slot) const
{
    if (slot >= accounts_.size())
    {
        return Status::invalid_argument("module memory slot is out of range");
    }
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    return Status::success();
}

Status ModuleMemory::open(usize slot)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (!clean(slot))
    {
        return Status::busy("module slot still holds kernel memory");
    }
    return Status::success();
}

bool ModuleMemory::clean(usize slot) const
{
    if (slot >= accounts_.size())
    {
        return false;
    }
    const auto& account = accounts_[slot];
    return account.heap.used() == 0 && account.pages.used() == 0;
}

ModuleMemoryUsage ModuleMemory::usage(usize slot) const
{
    if (slot >= accounts_.size())
    {
        return {};
    }
    const auto& account = accounts_[slot];
    return {
        account.heap.used(),
        account.objects.load(std::memory_order_relaxed),
        account.pages.used(),
        account.runs.load(std::memory_order_relaxed)
    };
}

Result<void*> ModuleMemory::allocate(usize slot, usize size, AllocationContext context)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (size == 0)
    {
        return Status::invalid_argument("module allocation is empty");
    }
    if (context == AllocationContext::boot)
    {
        return Status::invalid_argument("modules allocate in the kernel or atomic context");
    }
    if (objects_ == nullptr)
    {
        return Status::not_initialized("kernel object allocator is not available");
    }
    auto& account = accounts_[slot];
    auto object = objects_->allocate(size, account.heap, context);
    if (!object)
    {
        return object.status();
    }
    zero(reinterpret_cast<uptr>(object.value()), size);
    account.objects.fetch_add(1, std::memory_order_relaxed);
    return object;
}

Status ModuleMemory::free(usize slot, void* object, usize size)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (object == nullptr || size == 0)
    {
        return Status::invalid_argument("module release needs an object and its size");
    }
    if (objects_ == nullptr)
    {
        return Status::not_initialized("kernel object allocator is not available");
    }
    auto& account = accounts_[slot];
    if (auto status = objects_->release(object, size, account.heap); !status)
    {
        return status;
    }
    account.objects.fetch_sub(1, std::memory_order_relaxed);
    return Status::success();
}

Result<PhysicalFrame> ModuleMemory::allocate_pages(
    usize slot,
    usize order,
    AllocationContext context,
    uptr maximum_start
)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (order > module_page_max_order)
    {
        return Status::invalid_argument("module page run order is above the largest run");
    }
    if (context == AllocationContext::boot)
    {
        return Status::invalid_argument("modules allocate in the kernel or atomic context");
    }
    auto& account = accounts_[slot];
    const usize count = usize{1} << order;
    const usize page = frames_->page_size();
    auto head = frames_->allocate_contiguous(count, account.pages, count * page, 0, maximum_start);
    if (!head)
    {
        return head.status();
    }
    for (usize i = 0; i < count; ++i)
    {
        auto frame = i == 0 ? Result<PhysicalFrame>{head.value()} : frames_->handle_at(head.value().index + i);
        auto* descriptor = frame ? frames_->descriptor(frame.value()) : nullptr;
        if (descriptor == nullptr)
        {
            static_cast<void>(frames_->release_contiguous(head.value(), count, account.pages));
            return Status::fault("module page run lost a frame during setup");
        }
        descriptor->kind = static_cast<u8>(PageKind::module_page);
        descriptor->flags = static_cast<u8>(order | (i == 0 ? module_page_head : 0));
        descriptor->pins = owner_tag(slot);
        descriptor->references = i == 0 ? 1 : 0;
    }
    zero(head.value().address, count * page);
    account.runs.fetch_add(1, std::memory_order_relaxed);
    return head;
}

PageDescriptor* ModuleMemory::head_descriptor(const PhysicalFrame& head) const
{
    if (!bound())
    {
        return nullptr;
    }
    auto* descriptor = frames_->descriptor(head);
    if (descriptor == nullptr || descriptor->kind != static_cast<u8>(PageKind::module_page)
        || (descriptor->flags & module_page_head) == 0 || descriptor->pins == 0 || descriptor->pins > accounts_.size())
    {
        return nullptr;
    }
    return descriptor;
}

Status ModuleMemory::get_pages(const PhysicalFrame& head)
{
    const PagesGuard guard(pages_lock_);
    auto* descriptor = head_descriptor(head);
    if (descriptor == nullptr)
    {
        return Status::invalid_argument("not the head of a live module page run");
    }
    if (descriptor->references == 0)
    {
        return Status::invalid_argument("module page run is being released");
    }
    if (descriptor->references == ~u32{0})
    {
        return Status::overflow("module page run reference count is saturated");
    }
    ++descriptor->references;
    return Status::success();
}

Status ModuleMemory::put_pages(const PhysicalFrame& head)
{
    const PagesGuard guard(pages_lock_);
    auto* descriptor = head_descriptor(head);
    if (descriptor == nullptr)
    {
        return Status::invalid_argument("not the head of a live module page run");
    }
    if (descriptor->references == 0)
    {
        return Status::invalid_argument("module page run has no reference to drop");
    }
    if (--descriptor->references != 0)
    {
        return Status::success();
    }
    // The last reference returns the run (frame lock inside this one).
    const usize slot = descriptor->pins - 1u;
    const usize count = usize{1} << (descriptor->flags & module_page_order_mask);
    auto& account = accounts_[slot];
    if (auto status = frames_->release_contiguous(head, count, account.pages); !status)
    {
        descriptor->references = 1;
        return status;
    }
    account.runs.fetch_sub(1, std::memory_order_relaxed);
    return Status::success();
}

Result<u32> ModuleMemory::page_references(const PhysicalFrame& head) const
{
    const PagesGuard guard(pages_lock_);
    auto* descriptor = head_descriptor(head);
    if (descriptor == nullptr)
    {
        return Status::invalid_argument("not the head of a live module page run");
    }
    return descriptor->references;
}

Result<PhysicalFrame> ModuleMemory::page_of(uptr address) const
{
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    const usize page = frames_->page_size();
    auto index = frames_->index_of(address & ~(uptr{page} - 1));
    if (!index)
    {
        return index.status();
    }
    auto frame = frames_->handle_at(index.value());
    if (!frame)
    {
        return frame.status();
    }
    const auto* descriptor = frames_->descriptor(frame.value());
    if (descriptor == nullptr || descriptor->kind != static_cast<u8>(PageKind::module_page))
    {
        return Status::not_found("address is not in a module page");
    }
    return frame;
}

Result<PhysicalFrame> ModuleMemory::run_head(const PhysicalFrame& page) const
{
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    const auto* descriptor = frames_->descriptor(page);
    if (descriptor == nullptr || descriptor->kind != static_cast<u8>(PageKind::module_page))
    {
        return Status::invalid_argument("not a live module page");
    }
    if ((descriptor->flags & module_page_head) != 0)
    {
        return page;
    }
    const usize order = descriptor->flags & module_page_order_mask;
    const usize page_size = frames_->page_size();
    const uptr span = uptr{page_size} << order;
    const usize behind = (page.address & (span - 1)) / page_size;
    if (behind == 0 || behind > page.index)
    {
        return Status::fault("module page run head is not before its tail");
    }
    auto head = frames_->handle_at(page.index - behind);
    if (!head)
    {
        return head.status();
    }
    const auto* first = frames_->descriptor(head.value());
    if (first == nullptr || first->kind != static_cast<u8>(PageKind::module_page)
        || (first->flags & module_page_head) == 0 || (first->flags & module_page_order_mask) != order
        || first->pins != descriptor->pins)
    {
        return Status::fault("module page run head does not match its tail");
    }
    return head;
}

Result<u64> ModuleMemory::physical(uptr address, usize size) const
{
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    if (size == 0 || address > ~uptr{0} - (size - 1))
    {
        return Status::invalid_argument("memory range is empty or wraps");
    }
    const usize page = frames_->page_size();
    const uptr last = (address + (size - 1)) & ~(uptr{page} - 1);
    for (uptr at = address & ~(uptr{page} - 1);; at += page)
    {
        auto index = frames_->index_of(at);
        if (!index)
        {
            return Status::fault("memory range is not managed RAM");
        }
        if (!frames_->handle_at(index.value()))
        {
            return Status::fault("memory range includes a free frame");
        }
        if (at == last)
        {
            break;
        }
    }
    return direct_to_physical(address, direct_offset_);
}

Result<uptr> ModuleMemory::kernel_address(u64 physical_address, usize size) const
{
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    if (physical_address > static_cast<u64>(~uptr{0}))
    {
        return Status::fault("physical address is beyond the kernel's reach");
    }
    const uptr address = static_cast<uptr>(physical_address) + direct_offset_;
    if (direct_to_physical(address, direct_offset_) != physical_address)
    {
        return Status::fault("physical address has no direct-map alias");
    }
    auto checked = physical(address, size);
    if (!checked)
    {
        return checked.status();
    }
    return address;
}

} // namespace ok::memory
