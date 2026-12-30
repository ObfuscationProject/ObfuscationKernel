#include "ok/sched/process.hpp"

#include <cstddef>

namespace ok::sched
{
namespace
{

u8 byte_at(std::span<const std::byte> image, usize offset)
{
    return offset < image.size() ? std::to_integer<u8>(image[offset]) : 0;
}

u64 read_integer(std::span<const std::byte> image, usize offset, usize width, bool big_endian)
{
    u64 value = 0;
    for (usize i = 0; i < width; ++i)
    {
        const auto shift = (big_endian ? width - 1 - i : i) * 8;
        value |= static_cast<u64>(byte_at(image, offset + i)) << shift;
    }
    return value;
}

u16 elf_machine_for(arch::Architecture architecture)
{
    switch (architecture)
    {
        case arch::Architecture::x86_64:
            return 0x3e;
        case arch::Architecture::i386:
            return 0x03;
        case arch::Architecture::aarch64:
            return 0xb7;
        case arch::Architecture::arm32:
            return 0x28;
        case arch::Architecture::rv64:
        case arch::Architecture::rv32:
            return 0xf3;
        case arch::Architecture::mips:
        case arch::Architecture::mips64:
            return 0x08;
        case arch::Architecture::ppc:
            return 0x14;
        case arch::Architecture::loongarch64:
            return 0x102;
    }
    return 0;
}

bool range_end(uptr base, usize length, uptr& end)
{
    if (length == 0)
    {
        return false;
    }
    end = base + static_cast<uptr>(length);
    return end >= base;
}

bool ranges_overlap(memory::VmArea lhs, memory::VmArea rhs)
{
    uptr lhs_end = 0;
    uptr rhs_end = 0;
    if (!range_end(lhs.base, lhs.length, lhs_end) || !range_end(rhs.base, rhs.length, rhs_end))
    {
        return true;
    }
    return lhs.base < rhs_end && rhs.base < lhs_end;
}

usize elf_segment_permissions(u32 flags)
{
    usize permissions = memory::page_user;
    if ((flags & 0x4u) != 0)
    {
        permissions |= memory::page_read;
    }
    if ((flags & 0x2u) != 0)
    {
        permissions |= memory::page_write;
    }
    if ((flags & 0x1u) != 0)
    {
        permissions |= memory::page_execute;
    }
    return permissions;
}

} // namespace

void FileDescriptorTable::clear()
{
    for (auto& page : pages_)
    {
        auto* leaf = page.entries.load(std::memory_order_relaxed);
        page.entries.store(nullptr, std::memory_order_relaxed);
        release_file_page(page.pool, leaf);
        page.pool = nullptr;
    }
    small_ = {};
    used_ = reserved_ = exec_ = {};
    occupied_words_ = exec_words_ = full_words_ = 0;
    count_ = 0;
}

FileDescriptorTable& FileDescriptorTable::operator=(FileDescriptorTable&& other) noexcept
{
    if (this == &other)
    {
        return *this;
    }
    clear();
    small_ = other.small_;
    used_ = other.used_;
    reserved_ = other.reserved_;
    exec_ = other.exec_;
    occupied_words_ = other.occupied_words_;
    exec_words_ = other.exec_words_;
    full_words_ = other.full_words_;
    count_ = other.count_;
    for (usize i = 0; i < pages_.size(); ++i)
    {
        auto& source = other.pages_[i];
        pages_[i].pool = source.pool;
        pages_[i].entries.store(source.entries.load(std::memory_order_relaxed), std::memory_order_relaxed);
        source.entries.store(nullptr, std::memory_order_relaxed);
    }
    other.clear();
    return *this;
}

Status FileDescriptorTable::ensure(i32 fd, FilePages* pool, FilesLock* lock)
{
    if (static_cast<usize>(fd) >= max_process_fds)
    {
        return Status::invalid_argument("file descriptor out of range");
    }
    if (entry(fd))
    {
        return {};
    }
    auto* fresh = acquire_file_page<Leaf>(pool);
    {
        std::optional<FilesLock::Lock::Guard> guard;
        if (lock)
        {
            guard.emplace(lock->lock());
        }
        auto& page = pages_[(static_cast<usize>(fd) - local) / width];
        if (!page.entries.load(std::memory_order_relaxed))
        {
            if (!fresh)
            {
                return Status::no_memory("descriptor page unavailable");
            }
            page.pool = pool;
            page.entries.store(fresh, std::memory_order_release);
            return {};
        }
    }
    release_file_page(pool, fresh);
    return {};
}

Status FileDescriptorTable::open_slot(FdLike fd)
{
    if (auto status = ensure(fd, nullptr); !status)
    {
        return status;
    }
    auto slot = *entry(fd);
    if (slot.reservation)
    {
        return Status::invalid_argument("descriptor reserved");
    }
    slot.used = true;
    assign(fd, slot);
    return {};
}

Status FileDescriptorTable::close_slot(FdLike fd)
{
    const auto* slot = entry(fd);
    if (!slot || !slot->used)
    {
        return Status::not_found("file descriptor is not open");
    }
    if (slot->description != invalid_description)
    {
        return Status::invalid_argument("managed descriptors must be closed by the scheduler");
    }
    assign(fd, {});
    return {};
}

Status FileDescriptorTable::clone_from(const FileDescriptorTable& source)
{
    if (this == &source)
    {
        return {};
    }
    bool managed = has_reservations() || source.has_reservations();
    auto check = [&](i32, const FileDescriptor& slot) { managed |= slot.description != invalid_description; };
    visit(check);
    source.visit(check);
    if (managed)
    {
        return Status::invalid_argument("managed descriptors must be cloned by the scheduler");
    }
    FileDescriptorTable copy;
    for (auto fd = source.next_open(0); fd >= 0; fd = source.next_open(fd + 1))
    {
        if (auto status = copy.ensure(fd, nullptr); !status)
        {
            return status;
        }
        copy.assign(fd, *source.entry(fd));
    }
    *this = std::move(copy);
    return {};
}

bool FileDescriptorTable::contains(FdLike fd) const
{
    return static_cast<usize>(fd) < max_process_fds && ((used_[fd / 32] | reserved_[fd / 32]) & (1u << (fd % 32)));
}

Status MemoryMap::add_area(memory::VmArea area)
{
    if (area.length == 0)
    {
        return Status::invalid_argument("memory map area must be non-empty");
    }
    uptr ignored_end = 0;
    if (!range_end(area.base, area.length, ignored_end))
    {
        return Status::invalid_argument("memory map area wraps address space");
    }
    const auto position = above(area.base);
    if ((position && ranges_overlap(areas_[position - 1], area))
        || (position < count_ && ranges_overlap(areas_[position], area)))
    {
        return Status::already_exists("memory map area overlaps an existing area");
    }
    if (count_ == max_memory_areas)
    {
        return Status::overflow("memory map area capacity exceeded");
    }
    if (!areas_.ensure(pool_, count_ + 1))
    {
        return Status::no_memory("memory map page unavailable");
    }
    for (usize i = count_; i > position; --i)
    {
        areas_[i] = areas_[i - 1];
    }
    areas_[position] = area;
    ++count_;
    return Status::success();
}

void MemoryMap::merge_neighbours()
{
    usize used = 0;
    for (usize index = 0; index < count_; ++index)
    {
        const auto& area = areas_[index];
        if (used && areas_[used - 1].base + areas_[used - 1].length == area.base
            && areas_[used - 1].permissions == area.permissions)
        {
            areas_[used - 1].length += area.length;
        }
        else
        {
            areas_[used++] = area;
        }
    }
    count_ = used;
}

Status MemoryMap::clone_from(const MemoryMap& source)
{
    MemoryMap copy{source.pool_};
    if (!copy.areas_.ensure(copy.pool_, source.count_))
    {
        return Status::no_memory("memory map page unavailable");
    }
    for (usize i = 0; i < source.count_; ++i)
    {
        copy.areas_[i] = source.areas_[i];
    }
    copy.count_ = source.count_;
    *this = std::move(copy);
    return Status::success();
}

Status MemoryMap::replace_with(memory::VmArea area)
{
    MemoryMap replacement{pool_};
    if (auto status = replacement.add_area(area); !status.ok())
    {
        return status;
    }
    *this = std::move(replacement);
    return Status::success();
}

const memory::VmArea* MemoryMap::area(usize index) const
{
    return index < count_ ? &areas_[index] : nullptr;
}

usize MemoryMap::above(uptr address) const
{
    if (!count_ || areas_[count_ - 1].base <= address)
    {
        return count_; // A map is built upwards.
    }
    usize low = 0, high = count_ - 1;
    while (low < high)
    {
        const auto middle = low + (high - low) / 2;
        if (areas_[middle].base <= address)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    return low;
}

const memory::VmArea* MemoryMap::containing(uptr address, usize length) const
{
    const auto position = above(address);
    return position && areas_[position - 1].contains(address, length) ? &areas_[position - 1] : nullptr;
}

// An empty range at the end of an area belongs to that area, too.
const memory::VmArea* MemoryMap::ending_at(uptr address) const
{
    const auto position = above(address);
    return position > 1 && areas_[position - 2].contains(address, 0) ? &areas_[position - 2] : nullptr;
}

usize MemoryMap::unbacked_bytes(uptr begin, uptr end) const
{
    usize bytes = 0;
    const usize next = above(begin);
    for (usize i = next ? next - 1 : 0; i < count_ && areas_[i].base < end; ++i)
    {
        const auto& area = areas_[i];
        const uptr limit = area.base + area.length;
        if ((area.permissions & memory::page_unbacked) && limit > begin)
        {
            bytes += (limit < end ? limit : end) - (area.base > begin ? area.base : begin);
        }
    }
    return bytes;
}

bool MemoryMap::contains(uptr address, usize length) const
{
    return containing(address, length) || (!length && ending_at(address));
}

bool MemoryMap::allows_user_access(uptr address, usize length, usize permissions) const
{
    const auto allows = [&](const memory::VmArea* area)
    {
        return area && (area->permissions & memory::page_user) != 0 && (area->permissions & permissions) == permissions;
    };
    return allows(containing(address, length)) || (!length && allows(ending_at(address)));
}

Status MemoryMap::require_user_access(uptr address, usize length, usize permissions) const
{
    if (!contains(address, length))
    {
        return Status::not_found("user address is not mapped in this process");
    }
    return allows_user_access(address, length, permissions) ? Status::success()
                                                            : Status::denied("process memory access denied");
}

Status PidWaitQueue::block(ProcessId pid)
{
    if (blocked(pid))
    {
        return Status::already_exists("process is already blocked on wait queue");
    }
    return blocked_.push_back(pid);
}

Status PidWaitQueue::wake(ProcessId pid)
{
    for (usize i = 0; i < blocked_.size(); ++i)
    {
        if (blocked_[i] == pid)
        {
            return blocked_.erase_at(i);
        }
    }
    return Status::not_found("process is not blocked on wait queue");
}

bool PidWaitQueue::blocked(ProcessId pid) const
{
    for (const auto blocked_pid : blocked_)
    {
        if (blocked_pid == pid)
        {
            return true;
        }
    }
    return false;
}

Status ProcessControlBlock::configure(ProcessId pid, ProcessId parent, std::string_view name)
{
    pid_ = pid;
    console_epoch_ = 0;
    parent_pid_ = parent;
    // Standalone creation starts an independent session. Fork inherits the
    // actual parent's membership at the scheduler publication boundary.
    group_ = ProcessGroup{.id = pid};
    session_ = Session{.id = pid};
    has_execed_ = false;
    credentials_ = user::kernel_credentials();
    signals_ = {};
    resources_ = {};
    threads_ = {};
    for (auto* bank : banks_)
    {
        for (usize i = 0; bank && i < thread_bank_slots; ++i)
        {
            bank[i] = {};
        }
    }
    live_mask_ = record_mask_ = live_count_ = record_count_ = 0;
    children_.clear();
    state_ = TaskState::created;
    exit_code_ = 0;
    termination_signal_ = 0;
    dumpable_ = true;
    folded_io_ = {};
    executable_.clear();
    command_named_ = false;
    return name_.assign(name);
}

void ProcessControlBlock::set_command(std::string_view path, std::string_view arguments, std::string_view name)
{
    const AddressSpaceGate::Hold hold(resources_.mm);
    executable_.clear();
    if (path.starts_with('/'))
    {
        static_cast<void>(executable_.assign(path));
    }
    if (name.empty())
    {
        name = path;
    }
    if (const auto slash = name.rfind('/'); slash != std::string_view::npos)
    {
        name.remove_prefix(slash + 1);
    }
    static_cast<void>(command_name_.assign(name.substr(0, max_command_name - 1)));
    const usize size = arguments.size() < max_command_line ? arguments.size() : max_command_line;
    for (usize i = 0; i < size; ++i)
    {
        command_line_[i] = arguments[i];
    }
    // A cut last argument still ends with its NUL.
    if (size)
    {
        command_line_[size - 1] = '\0';
    }
    command_line_size_ = static_cast<u8>(size);
}

Status ProcessControlBlock::add_thread(ThreadId tid, arch::CpuContext context, TaskState state)
{
    auto* slot = free_thread_slot();
    if (!slot)
    {
        return Status::overflow("thread table capacity exceeded");
    }
    *slot = ThreadControlBlock{
        .tid = tid,
        .owner = pid_,
        .state = state,
        .context = context,
        .slot_state = state == TaskState::exited ? ThreadSlotState::exited : ThreadSlotState::live
    };
    update_slot(*slot);
    return Status::success();
}

ThreadControlBlock* ProcessControlBlock::main_thread()
{
    return const_cast<ThreadControlBlock*>(static_cast<const ProcessControlBlock&>(*this).main_thread());
}

ProcessState ProcessControlBlock::derived_state() const
{
#ifdef OK_SCHEDULER_WAIT_MODEL
    extern void observe_state_read(ProcessId);
    observe_state_read(pid_);
#endif
    const auto hold = observe_threads();
    if (state_ == TaskState::created || state_ == TaskState::zombie || state_ == TaskState::exited)
    {
        return state_;
    }
    bool runnable = false;
    for (const auto& thread : live_threads())
    {
        if (thread.state == TaskState::running)
        {
            return TaskState::running;
        }
        runnable |= thread.state == TaskState::runnable || thread.state == TaskState::created;
    }
    return runnable ? TaskState::runnable : TaskState::blocked;
}

const ThreadControlBlock* ProcessControlBlock::main_thread() const
{
    if (threads_[0].slot_state == ThreadSlotState::live && threads_[0].tid == pid_)
    {
        return &threads_[0];
    }
    for (const auto& thread : live_threads())
    {
        if (thread.slot_state == ThreadSlotState::live)
        {
            return &thread;
        }
    }
    return nullptr;
}

Status ProcessControlBlock::append_child(ProcessId child)
{
#ifdef OK_SCHEDULER_WAIT_MODEL
    extern void observe_child_link(ProcessId);
    observe_child_link(child);
#endif
    return children_.push_back(child);
}

Status ProcessControlBlock::add_child(ProcessId child)
{
    for (const auto pid : children_)
    {
        if (pid == child)
        {
            return Status::already_exists("child process already linked");
        }
    }
    return append_child(child);
}

Status ProcessControlBlock::remove_child(ProcessId child)
{
    usize i = 0;
    for (auto id : children_)
    {
        if (id == child)
        {
            return children_.erase_at(i);
        }
        ++i;
    }
    return Status::not_found("child process not linked");
}

Result<LoadedElf> ElfLoader::load(std::span<const std::byte> image, arch::Architecture architecture) const
{
    return load_prefix(image, image.size(), architecture);
}

Result<LoadedElf> ElfLoader::load_prefix(
    std::span<const std::byte> image,
    usize file_bytes,
    arch::Architecture architecture
) const
{
    if (image.size() > file_bytes)
    {
        return Status::invalid_argument("ELF prefix exceeds file size");
    }
    if (image.size() < 52)
    {
        return Status::invalid_argument("ELF image is too small");
    }
    if (byte_at(image, 0) != 0x7f || byte_at(image, 1) != 'E' || byte_at(image, 2) != 'L' || byte_at(image, 3) != 'F')
    {
        return Status::invalid_argument("ELF magic is invalid");
    }
    const bool elf64 = byte_at(image, 4) == 2;
    if (!elf64 && byte_at(image, 4) != 1)
    {
        return Status::invalid_argument("ELF class is invalid");
    }
    const usize header_size = elf64 ? 64 : 52;
    if (image.size() < header_size)
    {
        return Status::invalid_argument("ELF header is truncated");
    }
    const auto encoding = byte_at(image, 5);
    if (encoding != 1 && encoding != 2)
    {
        return Status::invalid_argument("ELF byte order is invalid");
    }
    const bool big_endian = encoding == 2;
    auto read16 = [&](usize offset) { return read_integer(image, offset, 2, big_endian); };
    auto read32 = [&](usize offset) { return read_integer(image, offset, 4, big_endian); };
    auto read64 = [&](usize offset) { return read_integer(image, offset, 8, big_endian); };
    if (byte_at(image, 6) != 1 || read32(20) != 1 || read16(elf64 ? 52 : 40) != header_size)
    {
        return Status::invalid_argument("ELF version or header size is invalid");
    }
    if (read16(18) != elf_machine_for(architecture))
    {
        return Status::invalid_argument("ELF architecture mismatch");
    }
    const auto type = read16(16);
    if (type != 2 && type != 3)
    {
        return Status::unsupported("ELF image is not executable");
    }
    const auto entry = elf64 ? read64(24) : read32(24);
    const auto phoff64 = elf64 ? read64(32) : read32(28);
    const auto phentsize = read16(elf64 ? 54 : 42);
    const auto phnum = read16(elf64 ? 56 : 44);
    constexpr u64 max_address = static_cast<u64>(~uptr{0});
    if (entry == 0 || entry > max_address)
    {
        return Status::invalid_argument("ELF entry is invalid");
    }
    if (phnum == 0 || phentsize < (elf64 ? 56u : 32u) || phoff64 < header_size || phoff64 > image.size()
        || phnum > (image.size() - static_cast<usize>(phoff64)) / phentsize)
    {
        return Status::invalid_argument("ELF program header table is out of range");
    }
    LoadedElf loaded{
        .entry = static_cast<uptr>(entry),
        .stack_pointer = static_cast<uptr>(0x800000),
        .static_executable = type == 2
    };
    bool entry_executable = false;
    for (usize i = 0; i < phnum; ++i)
    {
        const auto offset = static_cast<usize>(phoff64) + i * static_cast<usize>(phentsize);
        if (read32(offset) == 2 || read32(offset) == 3)
        {
            loaded.static_executable = false;
        }
        if (read32(offset) != 1)
        {
            continue;
        }
        const auto flags = static_cast<u32>(read32(offset + (elf64 ? 4 : 24)));
        const auto file_offset = elf64 ? read64(offset + 8) : read32(offset + 4);
        const auto virtual_address = elf64 ? read64(offset + 16) : read32(offset + 8);
        const auto file_size = elf64 ? read64(offset + 32) : read32(offset + 16);
        const auto memory_size = elf64 ? read64(offset + 40) : read32(offset + 20);
        const auto alignment = elf64 ? read64(offset + 48) : read32(offset + 28);
        if (memory_size < file_size || file_offset > file_bytes || file_size > file_bytes - file_offset
            || virtual_address > max_address || memory_size > max_address - virtual_address)
        {
            return Status::invalid_argument("ELF load segment is out of range");
        }
        if (alignment > 1
            && ((alignment & (alignment - 1)) != 0
                || (virtual_address & (alignment - 1)) != (file_offset & (alignment - 1))))
        {
            return Status::invalid_argument("ELF segment alignment is invalid");
        }
        if (memory_size == 0)
        {
            continue;
        }
        const memory::VmArea area{
            .base = static_cast<uptr>(virtual_address),
            .length = static_cast<usize>(memory_size),
            .permissions = elf_segment_permissions(flags)
        };
        for (const auto& segment : loaded.segments)
        {
            if (ranges_overlap(area, memory::VmArea{.base = segment.virtual_address, .length = segment.memory_size}))
            {
                return Status::invalid_argument("ELF load segments overlap");
            }
        }
        if (auto status = loaded.segments.push_back(
                LoadedElf::Segment{
                    .virtual_address = area.base,
                    .memory_size = area.length,
                    .file_size = static_cast<usize>(file_size),
                    .file_offset = static_cast<usize>(file_offset),
                    .permissions = area.permissions
                }
            );
            !status.ok())
        {
            return status;
        }
        if ((flags & 1u) && entry >= virtual_address && entry - virtual_address < memory_size)
        {
            entry_executable = true;
        }
    }
    if (loaded.segments.empty())
    {
        return Status::invalid_argument("ELF image has no loadable segments");
    }
    if (!entry_executable)
    {
        return Status::invalid_argument("ELF entry is not in an executable segment");
    }
    loaded.load_segments = loaded.segments.size();
    return loaded;
}

Result<ProcessId> ProcessManager::create_kernel_thread(std::string_view name, arch::CpuContext context)
{
    auto pid = scheduler_->create_process(name, context);
    if (!pid)
    {
        return pid.status();
    }
    if (auto status = scheduler_->set_runnable(pid.value()); !status.ok())
    {
        static_cast<void>(scheduler_->kill_process(pid.value()));
        return status;
    }
    return pid;
}

namespace
{
Result<MemoryMap> elf_memory_map(const LoadedElf& loaded)
{
    MemoryMap map;
    for (const auto& segment : loaded.segments)
    {
        if (auto status = map.add_area(
                memory::VmArea{
                    .base = segment.virtual_address,
                    .length = segment.memory_size,
                    .permissions = segment.permissions
                }
            );
            !status.ok())
        {
            return status;
        }
    }
    return map;
}
} // namespace

Result<ProcessId> ProcessManager::create_user_process(
    std::string_view name,
    std::span<const std::byte> elf_image,
    arch::Architecture architecture
)
{
    if (auto status = arch::validate_architecture(architecture); !status.ok())
    {
        return status;
    }
    auto loaded = elf_loader_.load(elf_image, architecture);
    if (!loaded)
    {
        return loaded.status();
    }
    auto map = elf_memory_map(loaded.value());
    if (!map)
    {
        return map.status();
    }
    const auto context = arch::configured_arch_operations().make_user_context(
        arch::UserEntry{.instruction_pointer = loaded.value().entry, .stack_pointer = loaded.value().stack_pointer}
    );
    auto pid = scheduler_->create_user_process(name, context);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = find(pid.value());
    process->memory_map() = std::move(map.value());
    process->set_credentials(user::default_user_credentials());
    static_cast<void>(scheduler_->set_runnable(pid.value()));
    return pid;
}

Result<ThreadId> ProcessManager::create_user_thread(ProcessId pid, arch::CpuContext context)
{
    if (context.mode != arch::PrivilegeMode::user)
    {
        return Status::invalid_argument("user thread context must use user privilege");
    }
    return scheduler_->create_thread(pid, context);
}

Result<ProcessId> ProcessManager::fork(ProcessId parent, bool publish)
{
    return scheduler_->fork_process(parent, publish);
}

Status ProcessManager::execve(ProcessId pid, std::span<const std::byte> elf_image, arch::Architecture architecture)
{
    if (auto status = arch::validate_architecture(architecture); !status.ok())
    {
        return status;
    }
    if (find(pid) == nullptr)
    {
        return Status::not_found("process not found");
    }
    auto loaded = elf_loader_.load(elf_image, architecture);
    if (!loaded)
    {
        return loaded.status();
    }
    auto map = elf_memory_map(loaded.value());
    if (!map)
    {
        return map.status();
    }
    const auto context = arch::configured_arch_operations().make_user_context(
        arch::UserEntry{.instruction_pointer = loaded.value().entry, .stack_pointer = loaded.value().stack_pointer}
    );
    return scheduler_->replace_image(pid, context, map.value());
}

Status ProcessManager::set_credentials(ProcessId pid, user::Credentials credentials)
{
    return scheduler_->set_credentials(pid, credentials);
}

Status ProcessManager::exit(ProcessId pid, i32 code)
{
    return scheduler_->exit_process(pid, code);
}

Status ProcessManager::exit_group(ProcessId pid, i32 code)
{
    return exit(pid, code);
}

Result<i32> ProcessManager::wait4(ProcessId parent, ProcessId child)
{
    return scheduler_->wait_process(parent, child);
}

Status ProcessManager::reparent_children(ProcessId from, ProcessId to)
{
    return scheduler_->reparent_children(from, to);
}

Status ProcessManager::cleanup_zombie(ProcessId pid)
{
    return scheduler_->reap_process(pid);
}

Process* ProcessManager::find(ProcessId pid)
{
    return scheduler_->find(pid);
}

const Process* ProcessManager::find(ProcessId pid) const
{
    return scheduler_->find(pid);
}

usize ProcessManager::zombie_count() const
{
    usize count = 0;
    for (const auto& process : scheduler_->processes())
    {
        if (process.state() == TaskState::zombie)
        {
            ++count;
        }
    }
    return count;
}

std::string_view task_state_name(TaskState state)
{
    switch (state)
    {
        case TaskState::created:
            return "created";
        case TaskState::runnable:
            return "runnable";
        case TaskState::running:
            return "running";
        case TaskState::blocked:
            return "blocked";
        case TaskState::zombie:
            return "zombie";
        case TaskState::exited:
            return "exited";
    }
    return "unknown";
}

} // namespace ok::sched
