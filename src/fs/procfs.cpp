#include "ok/fs/procfs.hpp"

namespace ok::fs
{
namespace
{
using Kind = ProcFileSystem::Kind;
constexpr std::array<std::string_view, ProcFileSystem::system_file_count>
    system_names{"stat", "meminfo", "uptime", "loadavg", "version", "cpuinfo", "sys"};
constexpr std::array<std::string_view, ProcFileSystem::pid_file_count> pid_names{
    "stat",
    "statm",
    "status",
    "cmdline",
    "comm",
    "exe",
    "task",
    "fd",
    "maps",
    "limits",
    "environ",
    "auxv",
    "mountinfo"
};
constexpr std::array<std::string_view, 7>
    control_names{"kernel", "vm", "random", "overcommit_memory", "uuid", "boot_id", "pid_max"};

constexpr Kind parent_of(Kind kind)
{
    switch (kind)
    {
        case Kind::kernel:
        case Kind::vm:
            return Kind::sys;
        case Kind::random:
        case Kind::pid_max:
            return Kind::kernel;
        case Kind::uuid:
        case Kind::boot_id:
            return Kind::random;
        case Kind::overcommit:
            return Kind::vm;
        default:
            return Kind::root;
    }
}

constexpr u64 tick_ns = 1000000000 / ProcFileSystem::user_hz;
constexpr u64 pid_inode_stride = 65536;

[[nodiscard]] std::string_view name_of(Kind kind)
{
    if (kind == Kind::self)
    {
        return "self";
    }
    if (kind >= Kind::kernel && kind < Kind::self)
    {
        return control_names[static_cast<usize>(kind) - static_cast<usize>(Kind::kernel)];
    }
    if (kind > Kind::pid)
    {
        return pid_names[static_cast<usize>(kind) - static_cast<usize>(Kind::pid_stat)];
    }
    return kind == Kind::root ? "/" : system_names[static_cast<usize>(kind) - static_cast<usize>(Kind::stat)];
}

using Text = ProcText;

[[nodiscard]] bool parse_pid(std::string_view text, u64& pid)
{
    if (text.empty() || text.size() > 19 || text.front() == '0')
    {
        return false;
    }
    pid = 0;
    for (const char value : text)
    {
        if (value < '0' || value > '9')
        {
            return false;
        }
        pid = pid * 10 + static_cast<u64>(value - '0');
    }
    return true;
}

[[nodiscard]] FixedString<21> decimal(u64 value)
{
    char digits[20];
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
    } while ((value /= 10) != 0);
    FixedString<21> text;
    while (count)
    {
        static_cast<void>(text.append(digits[--count]));
    }
    return text;
}

ProcSystem::Times combined(const ProcSystem& system)
{
    ProcSystem::Times sum{};
    for (u32 cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (system.online_cpus & (u32{1} << cpu))
        {
            const auto& times = system.times[cpu];
            sum.user += times.user;
            sum.system += times.system;
            sum.idle += times.idle;
        }
    }
    return sum;
}

void system_stat(Text& text, const ProcSystem& system)
{
    const auto line = [&](ProcSystem::Times times)
    {
        text.put(' ').number(times.user / tick_ns).put(" 0 ").number(times.system / tick_ns);
        text.put(' ').number(times.idle / tick_ns).put(" 0 0 0 0 0 0\n");
    };
    text.put("cpu ");
    line(combined(system));
    for (u32 cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (system.online_cpus & (u32{1} << cpu))
        {
            text.put("cpu").number(cpu);
            line(system.times[cpu]);
        }
    }
    text.put("ctxt ").number(system.switches).put("\nbtime ").number(system.boot_epoch_seconds);
    text.put("\nprocesses ").number(system.created_processes);
    text.put("\nprocs_running ").number(system.running).put("\nprocs_blocked 0\n");
}

void meminfo(Text& text, const ProcSystem& system)
{
    const auto line = [&](std::string_view label, u64 bytes)
    {
        text.put(label);
        for (usize i = label.size(); i < 16; ++i)
        {
            text.put(' ');
        }
        text.number(bytes / 1024, 8).put(" kB\n");
    };
    line("MemTotal:", system.total_memory);
    line("MemFree:", system.free_memory);
    line("MemAvailable:", system.free_memory);
    for (const std::string_view label : {"Buffers:", "Cached:", "SwapCached:", "SwapTotal:", "SwapFree:"})
    {
        line(label, 0);
    }
}

void pid_stat(Text& text, const ProcProcess& process, u64 page_size)
{
    text.number(process.tid ? process.tid : process.pid)
        .put(" (")
        .name(process.name.view())
        .put(") ")
        .put(process.state);
    for (const u64 value : {process.parent, process.group, process.session})
    {
        text.put(' ').number(value);
    }
    text.put(" 0 -1 ").number(process.kernel ? 0x00200000 : 0); // tty_nr, tpgid, flags (PF_KTHREAD)
    text.put(" 0 0 0 0 ").number(process.cpu_ns / tick_ns).put(" 0 0 0 ").number(20 + process.nice).put(' ');
    if (process.nice < 0)
    {
        text.put('-');
    }
    text.number(process.nice < 0 ? -process.nice : process.nice).put(' ');
    text.number(process.threads).put(" 0 ").number(process.start_ns / tick_ns);
    text.put(' ').number(process.virtual_pages * page_size).put(' ').number(process.resident_pages);
    // rsslim; then the code, stack and register addresses, the signal masks,
    // wchan and the swap counts, all zero: they need Linux's ptrace check.
    text.put(' ').number(static_cast<uptr>(~uptr{0})).put(" 0 0 0 0 0 0 0 0 0 0 0 0 17 ");
    text.number(process.processor).put(" 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
}

void pid_status(Text& text, const ProcProcess& process, u64 page_size)
{
    static constexpr std::array<std::pair<char, std::string_view>, 5> states{
        {{'R', "R (running)"}, {'S', "S (sleeping)"}, {'I', "I (idle)"}, {'T', "T (stopped)"}, {'Z', "Z (zombie)"}}
    };
    text.put("Name:\t").name(process.name.view()).put("\nState:\t");
    for (const auto& [state, words] : states)
    {
        if (state == process.state)
        {
            text.put(words);
        }
    }
    text.put("\nTgid:\t").number(process.pid).put("\nPid:\t").number(process.tid ? process.tid : process.pid);
    text.put("\nPPid:\t").number(process.parent).put("\nTracerPid:\t0");
    // Real, effective, saved and filesystem IDs.
    const auto& ids = process.credentials;
    text.put("\nUid:\t")
        .number(ids.uid)
        .put('\t')
        .number(ids.euid)
        .put('\t')
        .number(ids.suid)
        .put('\t')
        .number(ids.euid);
    text.put("\nGid:\t")
        .number(ids.gid)
        .put('\t')
        .number(ids.egid)
        .put('\t')
        .number(ids.sgid)
        .put('\t')
        .number(ids.egid);
    if (!process.kernel && process.state != 'Z')
    {
        text.put("\nVmSize:\t").number(process.virtual_pages * page_size / 1024, 8);
        text.put(" kB\nVmRSS:\t").number(process.resident_pages * page_size / 1024, 8).put(" kB");
    }
    text.put("\nThreads:\t").number(process.threads).put('\n');
}
} // namespace

std::string_view ProcFileSystem::ProcNode::name() const
{
    if (kind_ == Kind::link)
    {
        return owner_->links_[link_].name.view();
    }
    return kind_ == Kind::pid ? owner_->entries_[entry_].name.view() : name_of(kind_);
}

Metadata ProcFileSystem::metadata_of(Kind kind, u64 pid, const ProcProcess* process) const
{
    const bool folder = kind == Kind::root || (kind >= Kind::sys && kind <= Kind::random) || kind == Kind::pid
                        || kind == Kind::task || kind == Kind::fd,
               link = kind == Kind::self || kind == Kind::exe || kind == Kind::link;
    const auto type = folder ? NodeType::directory : link ? NodeType::symlink : NodeType::regular;
    // Linux gives procfs files size 0; a symlink's size is its target's here,
    // which the path walk reads by.
    Metadata result{
        .type = type,
        .size = 0,
        .mode = mode_for(
            type,
            (kind == Kind::auxv || kind == Kind::environ) ? 0400u
            : kind == Kind::fd                            ? 0500u
            : folder                                      ? 0555u
            : link                                        ? 0777u
                                                          : 0444u
        ),
        .uid = 0,
        .gid = 0,
        .link_count = folder ? 2u : 1u,
        .block_size = metadata_block_size,
        .blocks = 0
    };
    if (process)
    {
        result.uid = process->credentials.euid;
        result.gid = process->credentials.egid;
    }
    if (kind == Kind::self)
    {
        for (u64 rest = source_.self ? source_.self(source_.context) : 0; rest; rest /= 10)
        {
            ++result.size;
        }
    }
    auto& attributes = result.attributes;
    attributes.inode = pid ? pid * pid_inode_stride + static_cast<u64>(kind) : 1 + static_cast<u64>(kind);
    if (process && process->tid)
    {
        attributes.inode = process->tid * pid_inode_stride + pid_inode_stride / 2 + static_cast<u64>(kind);
    }
    attributes.mark(Attribute::inode);
    attributes.mark(Attribute::blocks512);
    for (auto* time : {&attributes.access, &attributes.modification, &attributes.change})
    {
        *time = {.seconds = 0, .nanoseconds = 0, .source = TimestampSource::kernel_fixed};
    }
    attributes.mark(Attribute::access_time);
    attributes.mark(Attribute::modification_time);
    attributes.mark(Attribute::change_time);
    return result;
}

Result<FixedString<96>> ProcFileSystem::target(u16 entry, i32 fd) const
{
    FixedString<96> path;
    if (source_.descriptor)
    {
        auto next = source_.descriptor(source_.context, entries_[entry].pid, fd, path);
        if (!next)
        {
            return next.status();
        }
        if (next.value() == fd)
        {
            return path;
        }
    }
    return Status::not_found("descriptor closed");
}

Result<Metadata> ProcFileSystem::ProcNode::query_metadata() const
{
    if (kind_ < Kind::pid)
    {
        return owner_->metadata_of(kind_, 0, nullptr);
    }
    const u64 pid = owner_->entries_[entry_].pid;
    ProcProcess process;
    if (!owner_->describe(owner_->entries_[entry_], process))
    {
        return Status::not_found("process ended");
    }
    auto meta = owner_->metadata_of(kind_, pid, &process);
    if (kind_ == Kind::exe && owner_->source_.executable)
    {
        auto path = owner_->source_.executable(owner_->source_.context, pid);
        if (!path)
        {
            return path.status();
        }
        meta.size = path.value().size();
    }
    if (kind_ == Kind::link)
    {
        const auto fd = owner_->links_[link_].fd;
        auto path = owner_->target(entry_, fd);
        if (!path)
        {
            return path.status();
        }
        meta.size = path.value().view().size();
        meta.attributes.inode += fd;
    }
    return meta;
}

Metadata ProcFileSystem::ProcNode::metadata() const
{
    auto current = query_metadata();
    return current ? current.value() : owner_->metadata_of(kind_, owner_->entries_[entry_].pid, nullptr);
}

Status ProcFileSystem::ProcNode::retain()
{
    if (kind_ < Kind::pid)
    {
        return Status::success();
    }
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard{owner_->gate_};
    if (!guard.status())
    {
        return guard.status();
    }
    if (kind_ == Kind::link)
    {
        ++owner_->links_[link_].references;
    }
    ++owner_->entries_[entry_].references;
    return Status::success();
}

Status ProcFileSystem::ProcNode::release()
{
    if (kind_ < Kind::pid)
    {
        return Status::success();
    }
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard{owner_->gate_};
    if (!guard.status())
    {
        return guard.status();
    }
    auto& references = owner_->entries_[entry_].references;
    if (!references)
    {
        return Status::invalid_argument("procfs node released without a retain");
    }
    if (kind_ == Kind::link)
    {
        --owner_->links_[link_].references;
    }
    --references;
    return Status::success();
}

bool ProcFileSystem::describe(const Entry& entry, ProcProcess& out) const
{
    if (entry.tid)
    {
        return source_.task && source_.task(source_.context, entry.pid, entry.tid - 1, out) && out.tid == entry.tid;
    }
    return source_.process && source_.process(source_.context, entry.pid, out);
}

ProcFileSystem::Entry* ProcFileSystem::entry_of(u64 pid, u64 tid)
{
    Entry *free = nullptr, *idle = nullptr;
    for (auto& entry : entries_)
    {
        if (entry.pid == pid && entry.tid == tid)
        {
            return &entry;
        }
        if (entry.references)
        {
            continue;
        }
        if (!entry.pid)
        {
            free = free ? free : &entry;
        }
        else if (ProcProcess process; !describe(entry, process))
        {
            free = free ? free : &entry;
        }
        else
        {
            idle = &entry;
        }
    }
    auto* entry = free ? free : idle;
    if (!entry)
    {
        return nullptr; // Every cached node is retained.
    }
    entry->pid = pid;
    entry->tid = tid;
    entry->name = decimal(tid ? tid : pid);
    return entry;
}

Node* ProcFileSystem::ProcNode::lookup(std::string_view child)
{
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard{owner_->gate_};
    return guard.status() ? find(child) : nullptr;
}

// One operation: between a lookup and its retain another CPU's walk could
// give the entry to another process.
Result<Node*> ProcFileSystem::ProcNode::lookup_child_retained(std::string_view child)
{
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard{owner_->gate_};
    if (!guard.status())
    {
        return guard.status();
    }
    auto* node = static_cast<ProcNode*>(find(child));
    if (!node)
    {
        return Status::not_found("directory entry not found");
    }
    if (node->kind_ >= Kind::pid)
    {
        if (node->kind_ == Kind::link)
        {
            ++owner_->links_[node->link_].references;
        }
        ++owner_->entries_[node->entry_].references;
    }
    return static_cast<Node*>(node);
}

Node* ProcFileSystem::ProcNode::find(std::string_view child)
{
    auto& owner = *owner_;
    if (kind_ >= Kind::sys && kind_ <= Kind::random)
    {
        if (child == "..")
        {
            if (kind_ == Kind::sys)
            {
                return &owner.root_;
            }
            if (parent_of(kind_) == Kind::sys)
            {
                return &owner.system_.back();
            }
            return &owner.controls_[0];
        }
        for (auto& item : owner.controls_)
        {
            if (parent_of(item.kind_) == kind_ && item.name() == child)
            {
                return &item;
            }
        }
        return nullptr;
    }
    if (kind_ == Kind::fd)
    {
        if (child == "..")
        {
            return &owner.entries_[entry_].directory;
        }
        u64 fd{};
        if ((child != "0" && !parse_pid(child, fd)) || fd >= 0x7fffffff || !owner.target(entry_, fd))
        {
            return nullptr;
        }
        Link* free = nullptr;
        for (auto& link : owner.links_)
        {
            if (link.references && link.node.entry_ == entry_ && link.fd == static_cast<i32>(fd))
            {
                return &link.node;
            }
            if (!link.references)
            {
                free = &link;
            }
        }
        if (!free)
        {
            return nullptr;
        }
        free->fd = fd;
        free->name = decimal(fd);
        free->node.owner_ = &owner;
        free->node.kind_ = Kind::link;
        free->node.entry_ = entry_;
        free->node.link_ = free - owner.links_.data();
        return &free->node;
    }
    if (kind_ == Kind::task)
    {
        if (child == "..")
        {
            return &owner.entries_[entry_].directory;
        }
        const auto pid = owner.entries_[entry_].pid;
        u64 tid{};
        ProcProcess process;
        if (!parse_pid(child, tid) || !owner.source_.task
            || !owner.source_.task(owner.source_.context, pid, tid - 1, process) || process.tid != tid)
        {
            return nullptr;
        }
        auto* entry = owner.entry_of(pid, tid);
        return entry ? &entry->directory : nullptr;
    }
    if (kind_ == Kind::pid)
    {
        const auto& entry = owner.entries_[entry_];
        if (child == "..")
        {
            if (!entry.tid)
            {
                return &owner.root_;
            }
            auto* parent = owner.entry_of(entry.pid);
            return parent ? parent->directory.find("task") : nullptr;
        }
        if (entry.tid && (child == "task" || child == "fd" || child == "exe"))
        {
            return nullptr;
        }
        ProcProcess process;
        if (!owner.describe(entry, process))
        {
            return nullptr;
        }
        for (auto& file : owner.entries_[entry_].files)
        {
            if (entry.tid && file.kind_ >= Kind::exe)
            {
                break;
            }
            if (file.name() == child)
            {
                return &file;
            }
        }
        return nullptr;
    }
    if (kind_ != Kind::root)
    {
        return nullptr;
    }
    if (child == "..")
    {
        return this;
    }
    for (auto& file : owner.system_)
    {
        if (file.name() == child)
        {
            return &file;
        }
    }
    if (!owner.source_.process)
    {
        return nullptr;
    }
    if (child == "self")
    {
        return &owner.self_;
    }
    u64 pid{};
    ProcProcess process;
    if (!parse_pid(child, pid) || !owner.source_.process(owner.source_.context, pid, process))
    {
        return nullptr;
    }
    auto* entry = owner.entry_of(pid);
    return entry ? &entry->directory : nullptr;
}

usize ProcFileSystem::ProcNode::next_directory_cookie(usize current, const DirectoryEntry& entry) const
{
    if (kind_ == Kind::fd)
    {
        return entry.metadata.attributes.inode % pid_inode_stride - static_cast<u64>(Kind::link) + 1;
    }
    if (kind_ == Kind::task)
    {
        return entry.metadata.attributes.inode / pid_inode_stride;
    }
    if (kind_ != Kind::root || entry.metadata.type != NodeType::directory)
    {
        return current + 1;
    }
    // The inode keeps the PID even if the process has already been reaped.
    const auto pid = entry.metadata.attributes.inode / pid_inode_stride;
    return system_file_count + (owner_->source_.self ? 1 : 0) + static_cast<usize>(pid);
}

Result<DirectoryListing> ProcFileSystem::ProcNode::list(DirectoryReadIntent intent) const
{
    auto listing = list_from(0, intent);
    if (!listing || listing.value().count < directory_listing_capacity)
    {
        return listing;
    }
    const auto next = next_directory_cookie(directory_listing_capacity - 1, listing.value().entries.back());
    auto more = list_from(next, intent);
    if (!more)
    {
        return more.status();
    }
    return more.value().count ? Result<DirectoryListing>{Status::overflow("more processes than one listing holds")}
                              : std::move(listing);
}

Result<DirectoryListing> ProcFileSystem::ProcNode::list_from(usize start, DirectoryReadIntent) const
{
    if (!directory())
    {
        return Status::not_directory("procfs file");
    }
    Result<DirectoryListing> result{std::in_place};
    auto& listing = result.value();
    const auto& source = owner_->source_;
    usize skip = start;
    const auto add = [&](std::string_view name, const Metadata& metadata)
    {
        if (skip)
        {
            --skip;
            return;
        }
        auto& entry = listing.entries[listing.count++];
        entry.metadata = metadata;
        static_cast<void>(entry.name.assign(name));
    };
    if (kind_ >= Kind::sys && kind_ <= Kind::random)
    {
        for (const auto& item : owner_->controls_)
        {
            if (parent_of(item.kind_) == kind_)
            {
                add(item.name(), item.metadata());
            }
        }
        return result;
    }
    if (kind_ == Kind::fd)
    {
        const auto pid = owner_->entries_[entry_].pid;
        ProcProcess process;
        if (!source.process(source.context, pid, process))
        {
            return Status::no_process("process ended");
        }
        skip = 0;
        while (source.descriptor && start < 0x7fffffff && listing.count < listing.entries.size())
        {
            FixedString<96> path;
            auto next = source.descriptor(source.context, pid, start, path);
            if (!next)
            {
                return next.status();
            }
            if (next.value() < 0)
            {
                break;
            }
            auto meta = owner_->metadata_of(Kind::link, pid, &process);
            meta.attributes.inode += next.value();
            meta.size = path.view().size();
            add(decimal(next.value()).view(), meta);
            start = next.value() + 1;
        }
        return result;
    }
    if (kind_ == Kind::task)
    {
        const auto pid = owner_->entries_[entry_].pid;
        ProcProcess process;
        if (!source.process(source.context, pid, process))
        {
            return Status::no_process("process ended");
        }
        skip = 0;
        while (source.task && listing.count < listing.entries.size() && source.task(source.context, pid, start, process)
               && process.tid > start)
        {
            add(decimal(process.tid).view(), owner_->metadata_of(Kind::pid, pid, &process));
            start = process.tid;
        }
        return result;
    }
    if (kind_ == Kind::pid)
    {
        const auto& entry = owner_->entries_[entry_];
        for (const auto& file : entry.files)
        {
            if (entry.tid && file.kind_ >= Kind::exe)
            {
                break;
            }
            add(file.name(), file.metadata());
        }
        return result;
    }
    if (source.self)
    {
        add("self", owner_->self_.metadata());
    }
    for (const auto& file : owner_->system_)
    {
        add(file.name(), file.metadata());
    }
    std::array<u64, 16> pids;
    // After the fixed names, the remainder is the last PID returned.
    u64 after = std::exchange(skip, 0);
    while (source.pids && listing.count < listing.entries.size())
    {
        const usize count = source.pids(source.context, after, pids);
        if (!count)
        {
            break;
        }
        for (usize i = 0; i < count && listing.count < listing.entries.size(); ++i)
        {
            after = pids[i];
            ProcProcess process;
            if (!source.process(source.context, after, process))
            {
                continue;
            }
            add(decimal(after).view(), owner_->metadata_of(Kind::pid, after, &process));
        }
    }
    return result;
}

Result<PathString> ProcFileSystem::ProcNode::directory_path(const Node& root) const
{
    PathString path;
    if (&root == this)
    {
        return path;
    }
    if (&root == &owner_->root_ && kind_ >= Kind::sys && kind_ <= Kind::random)
    {
        static_cast<void>(path.assign(
            kind_ == Kind::sys      ? "/sys"
            : kind_ == Kind::kernel ? "/sys/kernel"
            : kind_ == Kind::vm     ? "/sys/vm"
                                    : "/sys/kernel/random"
        ));
        return path;
    }
    if ((kind_ != Kind::pid && kind_ != Kind::fd && kind_ != Kind::task) || &root != &owner_->root_)
    {
        return Status::not_found("directory is outside this root");
    }
    static_cast<void>(path.append('/'));
    const auto& entry = owner_->entries_[entry_];
    static_cast<void>(path.append(decimal(entry.pid).view()));
    if (kind_ == Kind::task || entry.tid)
    {
        static_cast<void>(path.append("/task"));
    }
    if (entry.tid)
    {
        static_cast<void>(path.append('/'));
        static_cast<void>(path.append(entry.name.view()));
    }
    if (kind_ == Kind::fd)
    {
        static_cast<void>(path.append("/fd"));
    }
    return path;
}

// The kernfs rule of /sys: opening a 0444 file for writing is EACCES for root too.
ControlNode ProcFileSystem::ProcNode::control_node() const
{
    if (directory() || kind_ == Kind::self || kind_ == Kind::exe || kind_ == Kind::link)
    {
        return {};
    }
    return {.kind = ControlNodeKind::attribute};
}

Result<usize> ProcFileSystem::ProcNode::read_link(std::span<std::byte> out) const
{
    const auto copy = [&](std::string_view text)
    {
        const auto count = text.size() < out.size() ? text.size() : out.size();
        for (usize i = 0; i < count; ++i)
        {
            out[i] = static_cast<std::byte>(text[i]);
        }
        return count;
    };
    const auto& source = owner_->source_;
    if (kind_ == Kind::link)
    {
        const auto path = owner_->target(entry_, owner_->links_[link_].fd);
        return path ? Result<usize>{copy(path.value().view())} : path.status();
    }
    if (kind_ == Kind::exe && source.executable)
    {
        auto path = source.executable(source.context, owner_->entries_[entry_].pid);
        return path ? Result<usize>{copy(path.value().view())} : path.status();
    }
    if (kind_ != Kind::self || !source.self)
    {
        return Status::invalid_argument("not a procfs link");
    }
    return copy(decimal(source.self(source.context)).view());
}

Result<FileBuffer> ProcFileSystem::ProcNode::read(usize offset, usize count) const
{
    if (directory())
    {
        return Status::is_directory("procfs directory");
    }
    const auto& source = owner_->source_;
    Result<FileBuffer> result{std::in_place};
    Text text{result.value(), offset, count};
    if (kind_ == Kind::self)
    {
        if (source.self)
        {
            text.number(source.self(source.context));
        }
        return result;
    }
    if (kind_ == Kind::link)
    {
        auto path = owner_->target(entry_, owner_->links_[link_].fd);
        if (!path)
        {
            return path.status();
        }
        text.put(path.value().view());
        return result;
    }
    if (kind_ == Kind::exe)
    {
        if (!source.executable)
        {
            return Status::not_found("no executable path");
        }
        auto path = source.executable(source.context, owner_->entries_[entry_].pid);
        if (!path)
        {
            return path.status();
        }
        text.put(path.value().view());
        return result;
    }
    if (!source.system || !source.process)
    {
        return Status::not_initialized("procfs has no source");
    }
    const auto system = source.system(source.context);
    if (kind_ > Kind::pid)
    {
        ProcProcess process;
        if (!owner_->describe(owner_->entries_[entry_], process))
        {
            return Status::no_process("process ended");
        }
        if (kind_ >= Kind::maps && kind_ <= Kind::mountinfo)
        {
            if (!source.detail)
            {
                return Status::not_found("no process detail source");
            }
            auto detail = static_cast<ProcDetail>(static_cast<u8>(kind_) - static_cast<u8>(Kind::maps));
            if (auto status = source.detail(source.context, process.pid, detail, text); !status)
            {
                return status;
            }
            return result;
        }
        switch (kind_)
        {
            case Kind::pid_stat:
                pid_stat(text, process, system.page_size);
                break;
            case Kind::pid_status:
                pid_status(text, process, system.page_size);
                break;
            case Kind::pid_statm:
                text.number(process.virtual_pages).put(' ').number(process.resident_pages).put(" 0 0 0 ");
                text.number(process.virtual_pages).put(" 0\n");
                break;
            case Kind::pid_cmdline:
                text.put(std::string_view{process.command_line.data(), process.command_line_size});
                break;
            default:
                text.name(process.name.view()).put('\n');
                break;
        }
        return result;
    }
    switch (kind_)
    {
        case Kind::cpuinfo:
            for (u32 cpu = 0; cpu < 32; ++cpu)
            {
                if (!(system.online_cpus & (1u << cpu)))
                {
                    continue;
                }
                text.put("processor\t: ").number(cpu).put("\nmodel name\t: ").put(source.machine).put("\n\n");
            }
            break;
        case Kind::overcommit:
            text.put("0\n");
            break;
        case Kind::pid_max:
            text.put("1073741824\n");
            break;
        case Kind::uuid:
        case Kind::boot_id:
        {
            const bool boot = kind_ == Kind::boot_id;
            std::array<std::byte, 16> id{};
            if (boot && owner_->boot_state_.load(std::memory_order_acquire) == 2)
            {
                id = owner_->boot_id_;
            }
            else
            {
                if (!source.random)
                {
                    return Status::would_block("no entropy source");
                }
                auto read = source.random(source.context, id);
                if (!read || read.value() != id.size())
                {
                    return Status::would_block("entropy unavailable");
                }
                id[6] = (id[6] & std::byte{15}) | std::byte{0x40};
                id[8] = (id[8] & std::byte{63}) | std::byte{0x80};
                if (boot)
                {
                    u8 empty = 0;
                    if (owner_->boot_state_.compare_exchange_strong(empty, 1))
                    {
                        owner_->boot_id_ = id;
                        owner_->boot_state_.store(2, std::memory_order_release);
                    }
                    else if (empty == 2)
                    {
                        id = owner_->boot_id_;
                    }
                    else
                    {
                        return Status::would_block("boot ID initialization in progress");
                    }
                }
            }
            for (usize i = 0; i < id.size(); ++i)
            {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                {
                    text.put('-');
                }
                text.hex(static_cast<u8>(id[i]), 2);
            }
            text.put('\n');
            break;
        }
        case Kind::stat:
            system_stat(text, system);
            break;
        case Kind::meminfo:
            meminfo(text, system);
            break;
        case Kind::uptime:
        {
            // Uptime, then the CPUs' idle time together, in seconds.
            const auto idle = combined(system).idle;
            const auto seconds = [&](u64 value, char end)
            { text.number(value / 1000000000).put('.').number(value / 10000000 % 100, 2, '0').put(end); };
            seconds(system.uptime_ns, ' ');
            seconds(idle, '\n');
            break;
        }
        case Kind::loadavg:
            // The kernel keeps no load averages.
            text.put("0.00 0.00 0.00 ").number(system.running).put('/').number(system.processes).put(' ');
            text.number(system.last_pid).put('\n');
            break;
        default:
            text.put("Linux version 6.13.0-obfuscation (ObfuscationKernel)\n");
            break;
    }
    return result;
}
} // namespace ok::fs
