#include "ok/fs/procfs.hpp"

#include "ok/ipc/sysv.hpp"
#include "ok/sched/mqueue_limits.hpp"

namespace ok::fs
{
namespace
{
using Kind = ProcFileSystem::Kind;
constexpr std::array<std::string_view, ProcFileSystem::system_file_count> system_names{
    "stat",
    "meminfo",
    "uptime",
    "loadavg",
    "version",
    "cpuinfo",
    "vmstat",
    "pressure",
    "interrupts",
    "mounts",
    "filesystems",
    "net",
    "sysvipc",
    "sys"
};
constexpr std::array<std::string_view, ProcFileSystem::pid_file_count> pid_names{
    "stat", "statm",  "status",  "cmdline", "comm",      "exe",          "task",
    "fd",   "fdinfo", "cwd",     "root",    "io",        "smaps_rollup", "wchan",
    "maps", "limits", "environ", "auxv",    "mountinfo", "smaps",        "oom_score_adj"
};
constexpr std::array<std::string_view, ProcFileSystem::control_count> control_names{
    "kernel",
    "vm",
    "random",
    "net",
    "ipv6",
    "conf",
    "eth0",
    "fs",
    "mqueue",
    "disable_ipv6",
    "use_tempaddr",
    "accept_ra",
    "queues_max",
    "msg_max",
    "msgsize_max",
    "msg_default",
    "msgsize_default",
    "bytes_max",
    "user_default",
    "waiters_max",
    "overcommit_memory",
    "uuid",
    "boot_id",
    "pid_max",
    "hostname",
    "ostype",
    "osrelease",
    "version",
    "domainname",
    "shmmax",
    "shmall",
    "shmmni",
    "sem",
    "msgmax",
    "msgmnb",
    "msgmni",
    "shm",
    "sem",
    "msg",
    "memory",
    "dev",
    "tcp",
    "tcp6",
    "udp",
    "unix"
};

constexpr Kind parent_of(Kind kind)
{
    switch (kind)
    {
        case Kind::kernel:
        case Kind::vm:
        case Kind::sys_net:
        case Kind::sys_fs:
            return Kind::sys;
        case Kind::ipv6:
            return Kind::sys_net;
        case Kind::conf:
            return Kind::ipv6;
        case Kind::eth0:
            return Kind::conf;
        case Kind::disable_ipv6:
        case Kind::use_tempaddr:
        case Kind::accept_ra:
            return Kind::eth0;
        case Kind::mqueue:
            return Kind::sys_fs;
        case Kind::random:
        case Kind::pid_max:
            return Kind::kernel;
        case Kind::uuid:
        case Kind::boot_id:
            return Kind::random;
        case Kind::overcommit:
            return Kind::vm;
        case Kind::ipc_shm:
        case Kind::ipc_sem:
        case Kind::ipc_msg:
            return Kind::sysvipc;
        case Kind::memory:
            return Kind::pressure;
        default:
            if (kind >= Kind::mq_queues_max && kind <= Kind::mq_waiters_max)
            {
                return Kind::mqueue;
            }
            return kind >= Kind::dev ? Kind::net : Kind::kernel;
    }
}

constexpr bool ipv6_control(Kind kind)
{
    return kind >= Kind::disable_ipv6 && kind <= Kind::accept_ra;
}

constexpr bool process_link(Kind kind)
{
    return kind == Kind::exe || kind == Kind::cwd || kind == Kind::process_root;
}

constexpr bool descriptor_node(Kind kind)
{
    return kind == Kind::link || kind == Kind::info;
}

constexpr u64 tick_ns = 1000000000 / ProcFileSystem::user_hz;
constexpr u64 pid_inode_stride = 65536;

[[nodiscard]] constexpr std::string_view name_of(Kind kind)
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

// Positional names and parent ranges must move together when sysctls are added.
static_assert(
    name_of(Kind::sysvipc) == "sysvipc" && name_of(Kind::sys) == "sys" && name_of(Kind::sys_fs) == "fs"
    && name_of(Kind::mqueue) == "mqueue" && name_of(Kind::mq_queues_max) == "queues_max"
    && name_of(Kind::mq_waiters_max) == "waiters_max" && name_of(Kind::shmmax) == "shmmax"
    && name_of(Kind::msgmni) == "msgmni" && name_of(Kind::ipc_shm) == "shm" && name_of(Kind::ipc_msg) == "msg"
    && name_of(Kind::unix_sockets) == "unix"
);

using Text = ProcText;
using IpcLimits = ipc::sysv::Limits;

void ipc_inventory(Text& text, Kind kind)
{
    auto& objects = ipc::sysv::objects;
    const ipc::sysv::Service::Lock::Guard guard(objects.lock);
    const auto prefix = [&](const ipc::sysv::Permission& p)
    {
        if (p.key < 0)
        {
            text.put('-');
        }
        text.number(p.key < 0 ? -i64{p.key} : p.key).put(' ').number(p.id).put(' ').base(p.mode, 1, 8).put(' ');
    };
    const auto ids = [&](const ipc::sysv::Permission& p)
    { text.put(' ').number(p.uid).put(' ').number(p.gid).put(' ').number(p.cuid).put(' ').number(p.cgid).put(' '); };
    if (kind == Kind::ipc_shm)
    {
        text.put("key shmid perms size cpid lpid nattch uid gid cuid cgid atime dtime ctime rss swap\n");
        for (const auto& s : objects.segments.slots)
        {
            if (s.id)
            {
                prefix(s);
                text.number(s.bytes).put(' ').number(s.creator).put(' ').number(s.last).put(' ').number(s.attached);
                ids(s);
                text.number(s.attach_time)
                    .put(' ')
                    .number(s.detach_time)
                    .put(' ')
                    .number(s.change)
                    .put(' ')
                    .number(s.resident * IpcLimits::page)
                    .put(" 0\n");
            }
        }
    }
    else if (kind == Kind::ipc_sem)
    {
        text.put("key semid perms nsems uid gid cuid cgid otime ctime\n");
        for (const auto& s : objects.sets.slots)
        {
            if (s.id)
            {
                prefix(s);
                text.number(s.count);
                ids(s);
                text.number(s.operation).put(' ').number(s.change).put('\n');
            }
        }
    }
    else
    {
        text.put("key msqid perms cbytes qnum lspid lrpid uid gid cuid cgid stime rtime ctime\n");
        for (const auto& q : objects.queues.slots)
        {
            if (q.id)
            {
                prefix(q);
                text.number(q.bytes).put(' ').number(q.count).put(' ').number(q.sender).put(' ').number(q.receiver);
                ids(q);
                text.number(q.sent).put(' ').number(q.received).put(' ').number(q.change).put('\n');
            }
        }
    }
}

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

void io_text(Text& text, const sched::IoTotals& io)
{
    text.put("rchar: ")
        .number(io.rchar)
        .put("\nwchar: ")
        .number(io.wchar)
        .put("\nsyscr: ")
        .number(io.syscr)
        .put("\nsyscw: ")
        .number(io.syscw)
        .put("\nread_bytes: ")
        .number(io.read_bytes)
        .put("\nwrite_bytes: ")
        .number(io.write_bytes)
        .put("\ncancelled_write_bytes: ")
        .number(io.cancelled_write_bytes)
        .put('\n');
}

void rollup(Text& text, const ProcProcess& process, u64 page_size)
{
    if (!process.last)
    {
        return;
    }
    text.base(process.first, 8).put('-').base(process.last, 8).put(" ---p 00000000 00:00 0 [rollup]\n");
    text.put("Rss:").number(process.resident_pages * page_size / 1024, 20).put(" kB\nSwap:                  0 kB\n");
}

Status fdinfo(Text& text, const ProcDescriptor& file, const ProcSource& source, u64 pid, i32 fd)
{
    text.put("pos:\t").number(file.position).put("\nflags:\t0").base(file.flags, 1, 8).put('\n');
    if (file.mount)
    {
        text.put("mnt_id:\t").number(file.mount).put('\n');
    }
    if (file.inode)
    {
        text.put("ino:\t").number(file.inode).put('\n');
    }
    if (file.event_id)
    {
        text.put("eventfd-count: ")
            .base(file.event_count)
            .put("\neventfd-id: ")
            .number(file.event_id)
            .put("\neventfd-semaphore: ")
            .number(file.semaphore)
            .put('\n');
    }
    if (file.signal)
    {
        text.put("sigmask:\t");
        if (file.mask[1])
        {
            text.base(file.mask[1], 16);
        }
        text.base(file.mask[0], 16).put('\n');
    }
    if (file.clock >= 0)
    {
        text.put("clockid: ").number(file.clock).put("\nticks: ").number(file.timer_ticks).put('\n');
        const auto time = [&](std::string_view name, u64 ns)
        { text.put(name).put(": (").number(ns / 1000000000).put(", ").number(ns % 1000000000).put(")\n"); };
        time("it_value", file.remaining);
        time("it_interval", file.interval);
    }
    if (file.reaped)
    {
        text.put("Pid:\t-1\nNSpid:\t-1\n");
    }
    else if (file.pid)
    {
        text.put("Pid:\t").number(file.pid).put("\nNSpid:\t").number(file.pid).put('\n');
    }
    const bool inotify = file.target.view() == "anon_inode:inotify";
    if (source.watch && (file.target.view() == "anon_inode:[eventpoll]" || inotify))
    {
        for (u32 cursor = 0; !text.full();)
        {
            ProcWatch watch;
            auto next = source.watch(source.context, pid, fd, file.installation, cursor, watch);
            if (!next)
            {
                return next.status();
            }
            if (!next.value())
            {
                break;
            }
            cursor = next.value();
            if (inotify)
            {
                text.put("inotify wd:").base(watch.fd);
                if (watch.inode)
                {
                    text.put(" ino:").base(watch.inode);
                }
                text.put(" mask:").base(watch.events).put(" ignored_mask:0\n");
                continue;
            }
            text.put("tfd: ")
                .number(watch.fd)
                .put(" events: ")
                .base(watch.events)
                .put(" data: ")
                .base(watch.data)
                .put("  pos:")
                .number(watch.position);
            if (watch.inode)
            {
                text.put(" ino:").base(watch.inode);
            }
            text.put('\n');
        }
    }
    return {};
}

Status mounts(Text& text, const ProcSource& source)
{
    if (!source.mount)
    {
        return Status::not_initialized("no mount table");
    }
    u32 generation{};
    for (u32 slot = 0; slot < mount_snapshot_capacity; ++slot)
    {
        MountSnapshot mount;
        if (auto status = source.mount(source.context, slot, mount); !status)
        {
            return status;
        }
        if (slot && generation != mount.generation)
        {
            return Status::busy("mount table changed");
        }
        generation = mount.generation;
        if (mount.covered || mount.state == MountSnapshotState::unused || mount.state == MountSnapshotState::detached)
        {
            continue;
        }
        const std::string_view path{mount.path.data(), mount.path_length};
        constexpr std::array<std::string_view, 7> types{"none", "ramfs", "proc", "devfs", "sysfs", "ext4", "vfat"};
        const auto type = types[static_cast<usize>(mount.provider.type)];
        text.put("none ");
        for (const char c : path)
        {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\\')
            {
                text.put('\\').base(static_cast<u8>(c), 3, 8);
            }
            else
            {
                text.put(c);
            }
        }
        text.put(' ')
            .put(type)
            .put(
                mount.provider.type == ProviderType::unknown ? " defaults"
                : mount.provider.read_only                   ? " ro"
                                                             : " rw"
            )
            .put(" 0 0\n");
    }
    return {};
}

Status sockets(Text& text, const ProcSource& source, Kind kind)
{
    if (!source.socket)
    {
        return Status::not_initialized("no socket table");
    }
    const bool local = kind == Kind::unix_sockets;
    text.put(
        local ? "Num       RefCount Protocol Flags    Type St Inode Path\n"
              : "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
    );
    for (u32 cursor = 0, index = 0; !text.full(); ++index)
    {
        ProcSocket item;
        auto next = source.socket(source.context, name_of(kind), cursor, item);
        if (!next)
        {
            return next.status();
        }
        if (!next.value())
        {
            break;
        }
        cursor = next.value();
        if (local)
        {
            text.put("00000000: ")
                .base(item.references, 8)
                .put(" 00000000 ")
                .base(item.listening ? 0x10000 : 0, 8)
                .put(item.datagram ? " 0002 " : " 0001 ")
                .base(item.state, 2)
                .put(' ')
                .number(item.inode);
            if (!item.path.empty())
            {
                text.put(' ');
                for (char c : item.path.view())
                {
                    text.put(!c ? '@' : c == '\n' || c == '\r' ? '?' : c);
                }
            }
        }
        else
        {
            const auto address = [&](const auto& words, u16 port)
            {
                for (usize i = 0; i < (kind == Kind::tcp6 ? 4u : 1u); ++i)
                {
                    text.base(words[i], 8);
                }
                text.put(':').base(port, 4).put(' ');
            };
            text.number(index, 4).put(": ");
            address(item.local, item.port);
            address(item.peer, item.remote);
            text.base(item.state, 2)
                .put(' ')
                .base(item.tx, 8)
                .put(':')
                .base(item.rx, 8)
                .put(" 00:00000000 ")
                .base(item.retransmits, 8)
                .put(' ')
                .number(item.uid)
                .put(" 0 ")
                .number(item.inode);
        }
        text.put('\n');
    }
    return {};
}

void interface_text(Text& text, const ProcInterface& device)
{
    text.put(
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls "
        "carrier compressed\n"
    );
    if (device.present)
    {
        text.put("  eth0: ")
            .number(device.rx_bytes)
            .put(' ')
            .number(device.received)
            .put(" 0 ")
            .number(device.dropped)
            .put(" 0 0 0 ")
            .number(device.multicast)
            .put(' ')
            .number(device.tx_bytes)
            .put(' ')
            .number(device.sent)
            .put(' ')
            .number(device.tx_errors)
            .put(' ')
            .number(device.tx_dropped)
            .put(" 0 0 0 0\n");
    }
}

void interrupts(Text& text, const ProcSource& source, const ProcSystem& system, bool aggregate)
{
    std::array<u64, smp::max_cpus> counts{};
    u64 total = 0;
    if (!aggregate)
    {
        text.put("           ");
        for (usize cpu = 0; cpu < counts.size(); ++cpu)
        {
            if (system.online_cpus & (1u << cpu))
            {
                text.put("CPU").number(cpu).put("       ");
            }
        }
        text.put('\n');
    }
    for (u16 vector = 0; source.interrupt && vector < 256; ++vector)
    {
        const auto name = source.interrupt(source.context, vector, counts);
        if (name.empty())
        {
            continue;
        }
        if (!aggregate)
        {
            text.number(vector, 4).put(':');
        }
        for (usize cpu = 0; cpu < counts.size(); ++cpu)
        {
            total += counts[cpu];
            if (!aggregate && (system.online_cpus & (1u << cpu)))
            {
                text.number(counts[cpu], 11);
            }
        }
        if (!aggregate)
        {
            text.put(' ').name(name).put('\n');
        }
    }
    if (aggregate)
    {
        text.put("intr ").number(total).put('\n');
    }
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
    text.put("ctxt ").number(system.switches);
    if (system.clock_known)
    {
        text.put("\nbtime ").number(system.boot_epoch_seconds);
    }
    text.put("\nprocesses ").number(system.created_processes);
    text.put("\nprocs_running ").number(system.running).put('\n');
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
    line("MemAvailable:", system.available);
    line("Cached:", system.cached_pages * system.page_size);
    line("Dirty:", system.dirty_pages * system.page_size);
    line("Zswap:", system.bins * system.page_size);
    line("Zswapped:", system.packed * system.page_size);
    for (const std::string_view label : {"SwapCached:", "SwapTotal:", "SwapFree:"})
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
    text.put(" 0 0 0 0 ")
        .number(process.cpu_ns / tick_ns)
        .put(' ')
        .number(process.system_ns / tick_ns)
        .put(' ')
        .number(process.child_user_ns / tick_ns)
        .put(' ')
        .number(process.child_system_ns / tick_ns)
        .put(' ')
        .number(20 + process.nice)
        .put(' ');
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
    if (descriptor_node(kind_))
    {
        return owner_->links_[link_].name.view();
    }
    return kind_ == Kind::pid ? owner_->entries_[entry_].name.view() : name_of(kind_);
}

Metadata ProcFileSystem::metadata_of(Kind kind, u64 pid, const ProcProcess* process) const
{
    const bool folder = kind == Kind::root || kind == Kind::pid || kind == Kind::task || kind == Kind::fd
                        || kind == Kind::fdinfo || kind == Kind::net || kind == Kind::sysvipc || kind == Kind::sys
                        || (kind >= Kind::kernel && kind <= Kind::mqueue) || kind == Kind::pressure,
               link = kind == Kind::self || process_link(kind) || kind == Kind::link;
    const auto type = folder ? NodeType::directory : link ? NodeType::symlink : NodeType::regular;
    // Linux gives procfs files size 0; a symlink's size is its target's here,
    // which the path walk reads by.
    Metadata result{
        .type = type,
        .provider = {ProviderType::proc, true},
        .size = 0,
        .mode = mode_for(
            type,
            kind == Kind::oom_adj || ipv6_control(kind)                                             ? 0644u
            : kind == Kind::auxv || kind == Kind::environ || kind == Kind::io || kind == Kind::info ? 0400u
            : kind == Kind::fd || kind == Kind::fdinfo                                              ? 0500u
            : folder                                                                                ? 0555u
            : link                                                                                  ? 0777u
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

Result<ProcDescriptor> ProcFileSystem::target(u16 index, i32 fd, u64 installation) const
{
    const auto& entry = entries_[index];
    if (source_.descriptor)
    {
        ProcDescriptor file;
        auto next = source_.descriptor(source_.context, entry.pid, fd, file);
        if (!next)
        {
            return next.status();
        }
        if (next.value() == fd && (!installation || installation == file.installation))
        {
            ProcProcess process;
            if (!describe(entry, process) || !process.inspect)
            {
                return Status::no_process("image retired");
            }
            return file;
        }
    }
    return Status::not_found("descriptor closed");
}

Result<PathString> ProcFileSystem::path(const Entry& entry, Kind kind) const
{
    ProcProcess process;
    if (!describe(entry, process))
    {
        return Status::no_process("image retired");
    }
    if (!process.inspect)
    {
        return Status::denied("private process link");
    }
    if (process.kernel || process.state == 'Z')
    {
        return Status::not_found("no user paths");
    }
    if (kind == Kind::process_root)
    {
        return PathString{"/"};
    }
    auto read = kind == Kind::exe ? source_.executable : source_.cwd;
    if (!read)
    {
        return Status::not_found("no path source");
    }
    auto result = read(source_.context, entry.pid);
    if (!describe(entry, process) || !process.inspect)
    {
        return Status::no_process("image retired");
    }
    return result;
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
    if (process_link(kind_))
    {
        auto path = owner_->path(owner_->entries_[entry_], kind_);
        if (!path)
        {
            return path.status();
        }
        meta.size = path.value().size();
    }
    if (descriptor_node(kind_))
    {
        const auto& link = owner_->links_[link_];
        auto file = owner_->target(entry_, link.fd, link.installation);
        if (!file)
        {
            return file.status();
        }
        meta.size = kind_ == Kind::link ? file.value().target.size() : 0;
        meta.attributes.inode += 2 * link.fd;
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
    if (descriptor_node(kind_))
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
    if (descriptor_node(kind_))
    {
        --owner_->links_[link_].references;
    }
    --references;
    return Status::success();
}

bool ProcFileSystem::sample(u64 pid, ProcProcess& out, ProcSample what) const
{
    return source_.sample ? source_.sample(source_.context, pid, out, what)
                          : source_.process && source_.process(source_.context, pid, out);
}

bool ProcFileSystem::describe(const Entry& entry, ProcProcess& out, ProcSample what) const
{
    const bool found =
        entry.tid ? source_.task && source_.task(source_.context, entry.pid, entry.tid - 1, out) && out.tid == entry.tid
                  : sample(entry.pid, out, what);
    return found && out.image == entry.image && (out.state == 'Z') == entry.zombie;
}

ProcFileSystem::Entry* ProcFileSystem::entry_of(u64 pid, u64 image, bool zombie, u64 tid)
{
    Entry* free = nullptr;
    for (auto& entry : entries_)
    {
        if (entry.pid == pid && entry.tid == tid && entry.image == image && entry.zombie == zombie)
        {
            return &entry;
        }
        // An unreferenced entry can be reused even if its old process lives.
        if (!entry.references && (!free || !entry.pid))
        {
            free = &entry;
        }
    }
    if (free)
    {
        free->pid = pid;
        free->tid = tid;
        free->image = image;
        free->zombie = zombie;
        free->name = decimal(tid ? tid : pid);
    }
    return free;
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
        if (descriptor_node(node->kind_))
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
    if (kind_ == Kind::pressure || kind_ == Kind::net || kind_ == Kind::sysvipc
        || (kind_ >= Kind::sys && kind_ <= Kind::mqueue))
    {
        if (child == "..")
        {
            if (kind_ == Kind::sys || kind_ == Kind::net || kind_ == Kind::sysvipc || kind_ == Kind::pressure)
            {
                return &owner.root_;
            }
            if (parent_of(kind_) == Kind::sys)
            {
                return &owner.system_.back();
            }
            return &owner.controls_[static_cast<usize>(parent_of(kind_)) - static_cast<usize>(Kind::kernel)];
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
    if (kind_ == Kind::fd || kind_ == Kind::fdinfo)
    {
        if (child == "..")
        {
            return &owner.entries_[entry_].directory;
        }
        u64 fd{};
        if ((child != "0" && !parse_pid(child, fd)) || fd >= 0x7fffffff)
        {
            return nullptr;
        }
        const auto file = owner.target(entry_, fd);
        if (!file)
        {
            return nullptr;
        }
        const auto kind = kind_ == Kind::fd ? Kind::link : Kind::info;
        Link* free = nullptr;
        for (auto& link : owner.links_)
        {
            if (link.references && link.node.kind_ == kind && link.installation == file.value().installation
                && link.node.entry_ == entry_ && link.fd == static_cast<i32>(fd))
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
        free->node.kind_ = kind;
        free->installation = file.value().installation;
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
            || !owner.source_.task(owner.source_.context, pid, tid - 1, process) || process.tid != tid
            || process.image != owner.entries_[entry_].image)
        {
            return nullptr;
        }
        auto* entry = owner.entry_of(pid, process.image, false, tid);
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
            auto* parent = owner.entry_of(entry.pid, entry.image, entry.zombie);
            return parent ? parent->directory.find("task") : nullptr;
        }
        ProcProcess process;
        if (!owner.describe(entry, process))
        {
            return nullptr;
        }
        for (auto& file : owner.entries_[entry_].files)
        {
            if ((!entry.tid || file.kind_ < Kind::exe) && file.name() == child)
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
    if (!parse_pid(child, pid) || !owner.sample(pid, process))
    {
        return nullptr;
    }
    auto* entry = owner.entry_of(pid, process.image, process.state == 'Z');
    return entry ? &entry->directory : nullptr;
}

usize ProcFileSystem::ProcNode::next_directory_cookie(usize current, const DirectoryEntry& entry) const
{
    if (kind_ == Kind::fd || kind_ == Kind::fdinfo)
    {
        return (entry.metadata.attributes.inode % pid_inode_stride - static_cast<u64>(Kind::link)) / 2 + 1;
    }
    if (kind_ == Kind::task)
    {
        return entry.metadata.attributes.inode / pid_inode_stride;
    }
    if (kind_ != Kind::root || entry.metadata.attributes.inode < pid_inode_stride)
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
    if (kind_ == Kind::pressure || kind_ == Kind::net || kind_ == Kind::sysvipc
        || (kind_ >= Kind::sys && kind_ <= Kind::mqueue))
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
    if (kind_ == Kind::fd || kind_ == Kind::fdinfo)
    {
        const auto pid = owner_->entries_[entry_].pid;
        ProcProcess process;
        if (!owner_->describe(owner_->entries_[entry_], process))
        {
            return Status::no_process("process ended");
        }
        skip = 0;
        while (source.descriptor && start < 0x7fffffff && listing.count < listing.entries.size())
        {
            ProcDescriptor file;
            auto next = source.descriptor(source.context, pid, start, file);
            if (!next)
            {
                return next.status();
            }
            if (next.value() < 0)
            {
                break;
            }
            auto meta = owner_->metadata_of(kind_ == Kind::fd ? Kind::link : Kind::info, pid, &process);
            meta.attributes.inode += 2 * next.value();
            meta.size = kind_ == Kind::fd ? file.target.size() : 0;
            add(decimal(next.value()).view(), meta);
            start = next.value() + 1;
        }
        if (!owner_->describe(owner_->entries_[entry_], process))
        {
            return Status::no_process("image retired");
        }
        return result;
    }
    if (kind_ == Kind::task)
    {
        const auto pid = owner_->entries_[entry_].pid;
        ProcProcess process;
        if (!owner_->describe(owner_->entries_[entry_], process))
        {
            return Status::no_process("process ended");
        }
        skip = 0;
        while (source.task && listing.count < listing.entries.size() && source.task(source.context, pid, start, process)
               && process.tid > start)
        {
            if (process.image != owner_->entries_[entry_].image)
            {
                return Status::no_process("image retired");
            }
            add(decimal(process.tid).view(), owner_->metadata_of(Kind::pid, pid, &process));
            start = process.tid;
        }
        return result;
    }
    if (kind_ == Kind::pid)
    {
        const auto& entry = owner_->entries_[entry_];
        ProcProcess process;
        if (!owner_->describe(entry, process))
        {
            return Status::no_process("image retired");
        }
        for (const auto& file : entry.files)
        {
            if (entry.tid && file.kind_ >= Kind::exe)
            {
                break;
            }
            add(file.name(), owner_->metadata_of(file.kind_, entry.pid, &process));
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
            if (!owner_->sample(after, process))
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
    if (&root == &owner_->root_
        && (kind_ == Kind::pressure || kind_ == Kind::net || kind_ == Kind::sysvipc
            || (kind_ >= Kind::sys && kind_ <= Kind::mqueue)))
    {
        static_cast<void>(path.assign(
            kind_ == Kind::pressure  ? "/pressure"
            : kind_ == Kind::net     ? "/net"
            : kind_ == Kind::sysvipc ? "/sysvipc"
            : kind_ == Kind::sys     ? "/sys"
            : kind_ == Kind::sys_net ? "/sys/net"
            : kind_ == Kind::ipv6    ? "/sys/net/ipv6"
            : kind_ == Kind::conf    ? "/sys/net/ipv6/conf"
            : kind_ == Kind::eth0    ? "/sys/net/ipv6/conf/eth0"
            : kind_ == Kind::kernel  ? "/sys/kernel"
            : kind_ == Kind::vm      ? "/sys/vm"
            : kind_ == Kind::sys_fs  ? "/sys/fs"
            : kind_ == Kind::mqueue  ? "/sys/fs/mqueue"
                                     : "/sys/kernel/random"
        ));
        return path;
    }
    if ((kind_ != Kind::pid && kind_ != Kind::fd && kind_ != Kind::fdinfo && kind_ != Kind::task)
        || &root != &owner_->root_)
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
    if (kind_ == Kind::fd || kind_ == Kind::fdinfo)
    {
        static_cast<void>(path.append(kind_ == Kind::fd ? "/fd" : "/fdinfo"));
    }
    return path;
}

// The kernfs rule of /sys: opening a 0444 file for writing is EACCES for root too.
ControlNode ProcFileSystem::ProcNode::control_node() const
{
    if (ipv6_control(kind_))
    {
        return {.network = true};
    }
    if (kind_ == Kind::oom_adj || directory() || kind_ == Kind::self || process_link(kind_) || kind_ == Kind::link)
    {
        return {};
    }
    return {.kind = ControlNodeKind::attribute, .network = kind_ >= Kind::dev && kind_ <= Kind::udp};
}

Status ProcFileSystem::ProcNode::write(usize offset, std::span<const std::byte> bytes)
{
    if (ipv6_control(kind_) ? !owner_->source_.ipv6_conf : (kind_ != Kind::oom_adj || !owner_->source_.adjust))
    {
        return Status::denied("read-only procfs file");
    }
    if (offset || bytes.empty() || bytes.size() > 32)
    {
        return Status::invalid_argument("invalid adjustment write");
    }
    if (bytes.back() == std::byte{'\n'})
    {
        bytes = bytes.first(bytes.size() - 1);
    }
    const bool negative = !bytes.empty() && bytes.front() == std::byte{'-'};
    if (negative || (!bytes.empty() && bytes.front() == std::byte{'+'}))
    {
        bytes = bytes.subspan(1);
    }
    if (bytes.empty())
    {
        return Status::invalid_argument("missing adjustment");
    }
    i32 value{};
    for (auto byte : bytes)
    {
        const int digit = std::to_integer<int>(byte) - '0';
        if (digit < 0 || digit > 9 || (value = value * 10 + digit) > 1000)
        {
            return Status::invalid_argument("invalid adjustment");
        }
    }
    if (ipv6_control(kind_))
    {
        const auto result = owner_->source_.ipv6_conf(owner_->source_.context, name(), negative ? -value : value);
        return result ? Status::success() : result.status();
    }
    const auto& entry = owner_->entries_[entry_];
    return owner_->source_.adjust(owner_->source_.context, entry.pid, entry.image, negative ? -value : value);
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
        const auto& link = owner_->links_[link_];
        const auto file = owner_->target(entry_, link.fd, link.installation);
        return file ? Result<usize>{copy(file.value().target.view())} : file.status();
    }
    if (process_link(kind_))
    {
        auto path = owner_->path(owner_->entries_[entry_], kind_);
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
    if (ipv6_control(kind_))
    {
        if (!source.ipv6_conf)
        {
            return Status::no_device("IPv6 configuration unavailable");
        }
        auto setting = source.ipv6_conf(source.context, name(), {});
        if (!setting)
        {
            return setting.status();
        }
        const i64 value = setting.value();
        if (value < 0)
        {
            text.put('-');
        }
        text.number(value < 0 ? -value : value).put('\n');
        return result;
    }
    if (kind_ == Kind::self)
    {
        if (source.self)
        {
            text.number(source.self(source.context));
        }
        return result;
    }
    const auto& entry = owner_->entries_[entry_];
    if (descriptor_node(kind_))
    {
        const auto& link = owner_->links_[link_];
        auto file = owner_->target(entry_, link.fd, link.installation);
        if (!file)
        {
            return file.status();
        }
        if (kind_ == Kind::info)
        {
            if (auto status = fdinfo(text, file.value(), source, entry.pid, link.fd); !status)
            {
                return status;
            }
            ProcProcess current;
            if (!owner_->describe(entry, current) || !current.inspect)
            {
                return Status::no_process("image retired");
            }
        }
        else
        {
            text.put(file.value().target.view());
        }
        return result;
    }
    if (process_link(kind_))
    {
        auto path = owner_->path(entry, kind_);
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
    if (kind_ > Kind::pid)
    {
        ProcProcess process;
        auto sample = kind_ == Kind::io ? ProcSample::io
                      : kind_ == Kind::pid_comm || kind_ == Kind::pid_cmdline || kind_ == Kind::wchan
                          ? ProcSample::command
                          : ProcSample::memory;
        if (!owner_->describe(entry, process, sample))
        {
            return Status::no_process("process ended");
        }
        if ((kind_ == Kind::io || kind_ == Kind::smaps_rollup) && !process.inspect)
        {
            return Status::denied("private process detail");
        }
        if (kind_ >= Kind::maps && kind_ <= Kind::smaps)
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
            if (!owner_->describe(entry, process))
            {
                return Status::no_process("image retired");
            }
            return result;
        }
        switch (kind_)
        {
            case Kind::pid_stat:
                pid_stat(text, process, source.page_size);
                break;
            case Kind::oom_adj:
                if (process.oom.adjustment < 0)
                {
                    text.put('-');
                }
                text.number(process.oom.adjustment < 0 ? -process.oom.adjustment : process.oom.adjustment).put('\n');
                break;
            case Kind::pid_status:
                pid_status(text, process, source.page_size);
                if (process.oom.killed)
                {
                    text.put("ExitReason:\tout of memory\nOomPages:\t").number(process.oom.pages).put("\nOomScore:\t");
                    if (process.oom.score < 0)
                    {
                        text.put('-');
                    }
                    text.number(process.oom.score < 0 ? -process.oom.score : process.oom.score).put('\n');
                }
                break;
            case Kind::pid_statm:
                text.number(process.virtual_pages)
                    .put(' ')
                    .number(process.resident_pages)
                    .put(' ')
                    .number(process.shared_pages)
                    .put(' ')
                    .number(process.text_pages)
                    .put(" 0 ")
                    .number(process.data_pages)
                    .put(" 0\n");
                break;
            case Kind::io:
                io_text(text, process.io);
                break;
            case Kind::smaps_rollup:
                rollup(text, process, source.page_size);
                break;
            case Kind::wchan:
                text.put('0');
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
    if (kind_ >= Kind::mq_queues_max && kind_ <= Kind::mq_waiters_max)
    {
        namespace mq = sched::mqueue;
        constexpr std::array values{
            mq::queues_max,
            mq::msg_max,
            mq::msgsize_max,
            mq::msg_default,
            mq::msgsize_default,
            mq::total_bytes,
            mq::user_bytes,
            mq::waiters_max
        };
        text.number(values[static_cast<usize>(kind_) - static_cast<usize>(Kind::mq_queues_max)]).put('\n');
        return result;
    }
    switch (kind_)
    {
        case Kind::net:
            return Status::is_directory("net");
        case Kind::tcp:
        case Kind::tcp6:
        case Kind::udp:
        case Kind::unix_sockets:
            if (auto status = sockets(text, source, kind_); !status)
            {
                return status;
            }
            return result;
        case Kind::dev:
            interface_text(text, source.interface ? source.interface(source.context) : ProcInterface{});
            return result;
        case Kind::mounts:
            if (auto status = mounts(text, source); !status)
            {
                return status;
            }
            return result;
        case Kind::filesystems:
            text.put("nodev\tramfs\nnodev\tproc\nnodev\tsysfs\nnodev\tdevfs\nnodev\ttmpfs\n\text4\n\tvfat\n");
            return result;
        case Kind::sysvipc:
            return Status::is_directory("sysvipc");
        case Kind::ipc_shm:
        case Kind::ipc_sem:
        case Kind::ipc_msg:
            ipc_inventory(text, kind_);
            return result;
        case Kind::sem_limits:
            text.number(IpcLimits::semmsl)
                .put('\t')
                .number(IpcLimits::semmns)
                .put('\t')
                .number(IpcLimits::semopm)
                .put('\t')
                .number(IpcLimits::semmni)
                .put('\n');
            return result;
        case Kind::shmmax:
        case Kind::shmall:
        case Kind::shmmni:
        case Kind::msgmax:
        case Kind::msgmnb:
        case Kind::msgmni:
            text.number(
                    kind_ == Kind::shmmax   ? ipc::sysv::objects.limits.shmmax
                    : kind_ == Kind::shmall ? ipc::sysv::objects.limits.shmall
                    : kind_ == Kind::shmmni ? IpcLimits::shmmni
                    : kind_ == Kind::msgmax ? IpcLimits::msgmax
                    : kind_ == Kind::msgmnb ? IpcLimits::msgmnb
                                            : IpcLimits::msgmni
            )
                .put('\n');
            return result;
        case Kind::hostname:
            if (!source.hostname)
            {
                return Status::not_initialized("no hostname");
            }
            text.put(source.hostname(source.context)).put('\n');
            return result;
        case Kind::ostype:
            text.put("Linux\n");
            return result;
        case Kind::osrelease:
            text.put("6.13.0-obfuscation\n");
            return result;
        case Kind::kernel_version:
            text.put("#1 ObfuscationKernel\n");
            return result;
        case Kind::domainname:
            text.put("(none)\n");
            return result;
        default:
            break;
    }
    const auto system = source.system(source.context);
    switch (kind_)
    {
        case Kind::interrupts:
            interrupts(text, source, system, false);
            break;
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
            if (boot && owner_->boot_ready_.load(std::memory_order_acquire))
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
                    if (!owner_->boot_claimed_.exchange(true, std::memory_order_acq_rel))
                    {
                        owner_->boot_id_ = id;
                        owner_->boot_ready_.store(true, std::memory_order_release);
                    }
                    else if (owner_->boot_ready_.load(std::memory_order_acquire))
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
            if (source.interrupt)
            {
                interrupts(text, source, system, true);
            }
            break;
        case Kind::meminfo:
            meminfo(text, system);
            break;
        case Kind::vmstat:
            text.put("nr_free_pages ")
                .number(system.free_memory / system.page_size)
                .put("\nnr_file_pages ")
                .number(system.cached_pages)
                .put("\nnr_dirty ")
                .number(system.dirty_pages)
                .put("\npgsteal ")
                .number(system.stolen)
                .put("\npgscan_anon ")
                .number(system.scanned)
                .put("\nzswpin ")
                .number(system.restored)
                .put("\nzero_pages ")
                .number(system.zero)
                .put("\noom_kill ")
                .number(system.kills)
                .put('\n');
            break;
        case Kind::memory:
        {
            text.put("some");
            usize index{};
            for (auto label : {" avg10=", " avg60=", " avg300="})
            {
                const auto value = system.stalls.percent_hundredths[index++];
                text.put(label).number(value / 100).put('.').number(value % 100, 2, '0');
            }
            text.put(" total=").number(system.stalls.microseconds).put('\n');
            break;
        }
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
            for (const auto load : system.load)
            {
                text.number(load / 100).put('.').number(load % 100, 2, '0').put(' ');
            }
            text.number(system.running).put('/').number(system.processes).put(' ');
            text.number(system.last_pid).put('\n');
            break;
        default:
            text.put("Linux version 6.13.0-obfuscation (ObfuscationKernel)\n");
            break;
    }
    return result;
}
} // namespace ok::fs
