// procfs (docs/modules/procfs.md) with a model source and the kernel's real
// scheduler accounting: the tree, the text ps, top and a task manager parse,
// modes and owners through the actual PosixService as root and uid 1000,
// descriptors that outlive their process, more processes than one listing,
// and CPU time on a stepped clock. Hosted model only; no guest claim.
#include "../../src/core/network_accounting.hpp"
#include "../../src/core/storage_accounting.hpp"
#include "../../src/smp/cpu_time.hpp"
#include "../../src/user/runtime/io_accounting.hpp"
#include "ok/abi/linux_dispatch.hpp"
#include "ok/abi/linux_open.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/interrupt/interrupt.hpp"
#include "ok/ipc/sysv.hpp"
#include "ok/net/interface.hpp"
#include "ok/posix/posix.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

using namespace ok;
static usize checks{};
#define CHECK(expression)                                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(expression))                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #expression);                                               \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
constinit fs::ProcFileSystem constant; // the kernel runs no dynamic initializers

struct Model
{
    std::array<fs::ProcProcess, sched::max_processes> processes{};
    net::EthernetInterface nic{};

    Model()
    {
        CHECK(nic.configure({{2, 1, 2, 3, 4, 5}, 1500, {}, true, []() -> std::optional<u64> { return 7; }}));
    }

    usize count{};
    u64 self{1}, installation{3};
    u32 flags{02000002};
    usize system_reads{}, descriptions{};
    bool retire_during_lookup{};
    fs::ProcSystem system{
        .uptime_ns = 12'340'000'000,
        .boot_epoch_seconds = 1700000000,
        .total_memory = 64 << 20,
        .free_memory = 40 << 20,
        .switches = 99,
        .created_processes = 7,
        .last_pid = 42,
        .processes = 3,
        .running = 1,
        .online_cpus = 0b101,
        .times = {{{1'500'000'000, 500'000'000, 10'340'000'000}, {5, 5, 5}, {300'000'000, 40'000'000, 12'000'000'000}}}
    };

    fs::ProcProcess& add(u64 pid, std::string_view name, u32 uid)
    {
        auto& process = processes[count++];
        process = {
            .pid = pid,
            .parent = 1,
            .group = pid,
            .session = pid,
            .state = 'S',
            .credentials = {.uid = uid, .gid = uid, .euid = uid, .egid = uid, .suid = uid, .sgid = uid},
            .threads = 1,
            .virtual_pages = 25,
            .resident_pages = 25,
            .shared_pages = 2,
            .text_pages = 3,
            .data_pages = 10,
            .image = 7,
            .first = 0x40000000,
            .last = 0x40019000
        };
        CHECK(process.name.assign(name));
        return process;
    }

    void remove(u64 pid)
    {
        for (usize i = 0; i < count; ++i)
        {
            if (processes[i].pid == pid)
            {
                processes[i] = processes[--count];
                return;
            }
        }
    }

    fs::ProcSource source()
    {
        return {
            .context = this,
            .pids =
                [](void* context, u64 after, std::span<u64> out)
            {
                auto& model = *static_cast<Model*>(context);
                usize found = 0;
                while (found < out.size())
                {
                    u64 next = ~u64{0};
                    for (usize i = 0; i < model.count; ++i)
                    {
                        if (model.processes[i].pid > after && model.processes[i].pid < next)
                        {
                            next = model.processes[i].pid;
                        }
                    }
                    if (next == ~u64{0})
                    {
                        break;
                    }
                    out[found++] = after = next;
                }
                return found;
            },
            .process =
                [](void* context, u64 pid, fs::ProcProcess& out)
            {
                auto& model = *static_cast<Model*>(context);
                for (usize i = 0; i < model.count; ++i)
                {
                    if (model.processes[i].pid == pid)
                    {
                        ++model.descriptions;
                        out = model.processes[i];
                        out.inspect = model.self == 1 || model.self == pid;
                        return true;
                    }
                }
                return false;
            },
            .system =
                [](void* context)
            {
                auto& model = *static_cast<Model*>(context);
                ++model.system_reads;
                return model.system;
            },
            .self = [](void* context) { return static_cast<Model*>(context)->self; },
            .descriptor = [](void* context, u64 pid, i32 start, fs::ProcDescriptor& file) -> Result<i32>
            {
                auto& model = *static_cast<Model*>(context);
                if (model.self != 1 && model.self != pid)
                {
                    return Status::denied("private descriptor");
                }
                file.flags = model.flags;
                file.position = 123;
                file.inode = 321;
                file.mount = 4;
                file.installation = model.installation;
                if (start > 42)
                {
                    return i32{-1};
                }
                static_cast<void>(file.target.assign("/etc/test"));
                return start ? 42 : 0;
            },
            .executable = [](void*, u64 pid) -> Result<PathString>
            {
                if (pid != 1)
                {
                    return Status::denied("private path");
                }
                return PathString{"/bin/init"};
            },
            .task =
                [](void* context, u64 pid, u64 after, fs::ProcProcess& out)
            {
                auto& model = *static_cast<Model*>(context);
                if (pid != 42 || !model.source().process(context, pid, out))
                {
                    return false;
                }
                for (const u64 tid : {42, 49, 51})
                {
                    if (tid > after && (tid == 42 || out.threads > 1))
                    {
                        out.tid = tid;
                        if (tid != 42)
                        {
                            CHECK(out.name.assign("worker"));
                        }
                        return true;
                    }
                }
                return false;
            },
            .detail = [](void*, u64, fs::ProcDetail kind, fs::ProcText& text) -> Status
            {
                text.put("record ").number(static_cast<u8>(kind));
                return {};
            },
            .random = [](void*, std::span<std::byte> bytes) -> Result<usize>
            {
                static u8 seed = 0;
                for (auto& b : bytes)
                {
                    b = static_cast<std::byte>(++seed);
                }
                return bytes.size();
            },
            .machine = "test",
            .adjust =
                [](void* context, u64 pid, u64 image, i32 value)
            {
                auto& model = *static_cast<Model*>(context);
                for (usize i = 0; i < model.count; ++i)
                {
                    if (model.processes[i].pid == pid && model.processes[i].image == image)
                    {
                        return model.processes[i].oom.adjust(value, model.self == 1);
                    }
                }
                return Status::no_process("ended");
            },
            .cwd = [](void* context, u64) -> Result<PathString>
            {
                auto& model = *static_cast<Model*>(context);
                if (model.retire_during_lookup)
                {
                    ++model.processes[0].image;
                }
                return PathString{"/tmp"};
            },
            .mount = [](void*, u32 slot, fs::MountSnapshot& out) -> Status
            {
                out.generation = 42;
                if (slot == 0)
                {
                    out.state = fs::MountSnapshotState::underlying_ram;
                    out.covered = true;
                    out.path[0] = '/';
                    out.path_length = 1;
                }
                if (slot == 1)
                {
                    out.state = fs::MountSnapshotState::owned_ram;
                    out.provider.type = fs::ProviderType::ramfs;
                    out.path = {'/', 'a', ' ', '\t', '\n', '\\'};
                    out.path_length = 6;
                }
                if (slot == 2)
                {
                    out.state = fs::MountSnapshotState::borrowed_provider;
                    out.provider = {fs::ProviderType::ext4, true};
                    out.path = {'/', 'p', 'r', 'o', 'c'};
                    out.path_length = 5;
                }
                return {};
            },
            .socket = [](void*, std::string_view type, u32 cursor, fs::ProcSocket& out) -> Result<u32>
            {
                if (cursor)
                {
                    return u32{};
                }
                out.inode = 77;
                out.uid = 23;
                out.references = 2;
                out.port = 443;
                out.state = type == "unix" ? 3 : 10;
                out.local[0] = 0x0100007f;
                static_cast<void>(out.path.assign("/socket\nline"));
                return u32{1};
            },
            .interface = [](void*) { return fs::ProcInterface{7, 9, 71, 92, 3, 5, 2, 1, true}; },
            .hostname = [](void*) -> std::string_view { return "host"; },
            .interrupt = [](void*, u16 vector, std::span<u64> counts) -> std::string_view
            {
                if (vector != 9)
                {
                    return {};
                }
                counts[0] = 5;
                counts[2] = 6;
                return "timer";
            },
            .ipv6_conf =
                [](void* context, std::string_view key, std::optional<i32> value)
            {
                auto& model = *static_cast<Model*>(context);
                bool admin = false;
                for (usize i = 0; i < model.count; ++i)
                {
                    if (model.processes[i].pid == model.self)
                    {
                        admin = model.processes[i].credentials.euid == 0;
                    }
                }
                return model.nic.ipv6_setting(key, value, admin);
            }
        };
    }
};

std::string text(const fs::Node* node)
{
    CHECK(node);
    auto read = node->read(0, 4096);
    CHECK(read);
    return {reinterpret_cast<const char*>(read.value().data.data()), read.value().size};
}

fs::Node* at(fs::ProcFileSystem& proc, std::string_view first, std::string_view second = {})
{
    auto* node = proc.root().lookup(first);
    return node && !second.empty() ? node->lookup(second) : node;
}

bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

namespace lu = abi::linux_user;

template <lu::Profile Profile>
void watch_profile()
{
    using namespace user::native;
    using O = lu::Operation;
    using Open = lu::OpenCodec<Profile>;
    sched::ThreadControlBlock thread{};
    for (auto op :
         {O::read,
          O::readv,
          O::pread64,
          O::preadv,
          O::preadv2,
          O::write,
          O::writev,
          O::pwrite64,
          O::pwritev,
          O::pwritev2,
          O::sendfile,
          O::sendfile64,
          O::copy_file_range})
    {
        if (const auto number = lu::Codec<Profile>::syscall_number(op))
        {
            const auto call = io_call(lu::ClassifiedCall<Profile>{*number}.operation());
            CHECK(call == io_call(op) && call != IoCall::none);
        }
    }
    complete_io(thread, io_call(O::readv), 0xffffffff);
    complete_io(thread, io_call(O::copy_file_range), 10);
    complete_io(thread, io_call(syscall::Number::write), -9);
    complete_io(thread, io_call(O::pread64), 0);
    complete_io(thread, io_call(O::open), 8);
    const auto counts = thread.io.read();
    CHECK(counts.syscr == 3 && counts.syscw == 2 && counts.rchar == 0x100000009 && counts.wchar == 10);

    Model model;
    auto& process = model.add(42, "test", 1000);
    process.io = counts;
    process.io.read_bytes = 4096;
    process.io.write_bytes = 8192;
    process.io.cancelled_write_bytes = 1024;
    sched::OpenFileDescription open{};
    open.flags = posix::o_RDWR | posix::o_APPEND | posix::o_NONBLOCK;
    open.large_file = true;
    model.flags = Open::status_flags(open) | Open::cloexec;
    constant.attach(model.source());
    auto* info = at(constant, "42", "fdinfo");
    CHECK(info && info->list().value().count == 2 && !info->lookup("1"));
    const auto row = info->list().value().entries[1];
    CHECK(info->next_directory_cookie(0, row) == 43 && row.metadata.type == fs::NodeType::regular);
    auto* file = info->lookup("42");
    CHECK(file && file->retain());
    char expected[128];
    std::snprintf(
        expected,
        sizeof expected,
        "pos:\t123\nflags:\t0%o\nmnt_id:\t4\nino:\t321\n",
        2u | Open::append | Open::nonblock | Open::cloexec | Open::largefile
    );
    CHECK(text(file) == expected);
    CHECK(file->metadata().mode == (fs::mode_regular | 0400));
    auto* link = at(constant, "42", "fd")->lookup("42");
    CHECK(link && link->retain() && file->metadata().attributes.inode != link->metadata().attributes.inode);
    ++model.installation;
    CHECK(!file->read(0, 128) && !link->query_metadata());
    CHECK(file->release() && link->release());

    auto* io = at(constant, "42", "io");
    CHECK(
        text(io)
        == "rchar: 4294967305\nwchar: 10\nsyscr: 3\nsyscw: 2\nread_bytes: 4096\nwrite_bytes: "
           "8192\ncancelled_write_bytes: 1024\n"
    );
    auto* rollup = at(constant, "42", "smaps_rollup");
    CHECK(text(rollup).starts_with("40000000-40019000 ---p ") && has(text(rollup), "100 kB\n"));
    CHECK(text(at(constant, "42", "wchan")) == "0");
    CHECK(text(at(constant, "42", "cwd")) == "/tmp" && text(at(constant, "42", "root")) == "/");
    CHECK(!model.system_reads);
    model.self = 51;
    CHECK(!io->read(0, 20) && !rollup->read(0, 10) && !info->list() && !at(constant, "42", "cwd")->query_metadata());
    CHECK(text(at(constant, "42", "comm")) == "test\n");
    model.self = 42;
    auto* old = at(constant, "42", "status");
    CHECK(old->retain() && old->read(0, 4));
    model.retire_during_lookup = true;
    CHECK(!at(constant, "42", "cwd")->read(0, 10));
    CHECK(process.name.assign("another"));
    CHECK(!old->read(4, 4096) && !old->query_metadata());
    CHECK(text(at(constant, "42", "comm")) == "another\n");
    CHECK(old->release());
    old = at(constant, "42", "stat");
    CHECK(old->retain() && old->read(0, 8));
    process.state = 'Z';
    CHECK(!old->read(8, 20) && !old->query_metadata());
    CHECK(has(text(at(constant, "42", "stat")), ") Z ") && old->release());
}

void system_files()
{
    Model model;
    model.system.cached_pages = 7;
    model.system.dirty_pages = 2;
    model.system.load = {1, 110, 273};
    constant.attach(model.source());
    model.system.stolen = 3;
    model.system.restored = 4;
    CHECK(
        text(at(constant, "vmstat"))
        == "nr_free_pages 10240\nnr_file_pages 7\nnr_dirty 2\npgsteal 3\npgscan_anon 0\nzswpin 4\nzero_pages "
           "0\noom_kill 0\n"
    );
    CHECK(has(text(at(constant, "meminfo")), "Cached:               28 kB"));
    CHECK(text(at(constant, "loadavg")) == "0.01 1.10 2.73 1/3 42\n");
    CHECK(has(text(at(constant, "stat")), "\nintr 11\n"));
    CHECK(!has(text(at(constant, "stat")), "procs_blocked"));
    model.system.clock_known = false;
    CHECK(!has(text(at(constant, "stat")), "btime "));
    CHECK(has(text(at(constant, "interrupts")), "9:          5          6 timer\n"));
    CHECK(has(text(at(constant, "mounts")), "/a\\040\\011\\012\\134 ramfs rw 0 0\n"));
    CHECK(has(text(at(constant, "mounts")), "none /proc ext4 ro 0 0\n"));
    CHECK(!has(text(at(constant, "mounts")), "none / ramfs"));
    CHECK(has(text(at(constant, "filesystems")), "nodev\tproc\n"));
    auto* kernel = at(constant, "sys", "kernel");
    CHECK(kernel && kernel->lookup("..") == at(constant, "sys") && kernel->list().value().count == 14);
    ipc::sysv::objects.limits = ipc::sysv::ShmLimits::from_pool(32768);
    CHECK(text(kernel->lookup("shmmax")) == "33554432\n");
    CHECK(text(kernel->lookup("shmmni")) == "16\n");
    CHECK(text(kernel->lookup("shmall")) == "16384\n");
    CHECK(text(kernel->lookup("sem")) == "32\t512\t32\t16\n");
    CHECK(text(kernel->lookup("msgmax")) == "2048\n");
    CHECK(text(kernel->lookup("msgmni")) == "16\n");
    CHECK(text(kernel->lookup("msgmnb")) == "8192\n");
    auto* inventory = at(constant, "sysvipc");
    auto* queues = at(constant, "sys", "fs")->lookup("mqueue");
    std::array<bool, 256> seen{};
    for (auto* directory : {kernel, inventory, queues})
    {
        CHECK(directory);
        const auto listing = directory->list();
        CHECK(listing);
        for (usize i = 0; i < listing.value().count; ++i)
        {
            const auto& entry = listing.value().entries[i];
            const auto number = entry.metadata.attributes.inode;
            CHECK(number && number < seen.size() && !seen[number]);
            seen[number] = true;
            auto* node = directory->lookup(entry.name.view());
            CHECK(node && node->metadata().attributes.inode == number);
        }
    }
    CHECK(inventory && inventory->list().value().count == 3 && inventory->lookup("..") == &constant.root());
    auto& ipc_model = ipc::sysv::objects;
    const auto set = ipc_model.semget({1, 10, 20}, -5, 2, 01640, 99);
    CHECK(set > 0 && has(text(inventory->lookup("sem")), "-5 32768 640 2 10 20 10 20 0 99\n"));
    ipc_model.sets.slots[0] = {};
    auto& segment = ipc_model.segments.slots[0];
    segment.id = 32768;
    segment.bytes = 33554432;
    segment.resident = 2;
    CHECK(has(text(inventory->lookup("shm")), "key shmid perms size"));
    CHECK(has(text(inventory->lookup("shm")), " 8192 0\n"));
    segment = {};
    CHECK(has(text(inventory->lookup("msg")), "key msqid perms cbytes"));
    CHECK(text(kernel->lookup("osrelease")) == "6.13.0-obfuscation\n" && text(kernel->lookup("hostname")) == "host\n");
    CHECK(has(text(at(constant, "net", "dev")), "eth0: 71 7 0 3 0 0 0 2 92 9 1 5 "));
    CHECK(has(text(at(constant, "net", "tcp")), "0100007F:01BB 00000000:0000 0A "));
    CHECK(has(text(at(constant, "net", "tcp6")), "0100007F000000000000000000000000:01BB "));
    CHECK(has(text(at(constant, "net", "udp")), " 23 0 77\n"));
    CHECK(has(text(at(constant, "net", "unix")), "00000000: 00000002 00000000 00000000 0001 03 77 /socket?line\n"));
    auto* sockets = at(constant, "net", "tcp");
    auto all = text(sockets);
    std::string pieces;
    for (usize offset = 0; offset < all.size(); offset += 7)
    {
        auto part = sockets->read(offset, 7);
        CHECK(part);
        pieces.append(reinterpret_cast<const char*>(part.value().data.data()), part.value().size);
    }
    CHECK(all == pieces);
    CHECK(!at(constant, "softirqs") && !at(constant, "diskstats") && !at(constant, "partitions"));
    std::array<std::byte, 7> frame{std::byte{1}};
    received_frame(frame);
    CHECK(sent_frame({}, 3));
    CHECK(!sent_frame(Status::would_block(), 3));
    CHECK(link_traffic[0].rx_bytes == 7 && link_traffic[0].tx_bytes == 3 && link_traffic[0].multicast == 1);
    interrupt::InterruptDispatcher irqs;
    CHECK(irqs.register_callback(77, "test", nullptr, [](void*, arch::TrapFrame&) { return Status{}; }));
    arch::TrapFrame trap{};
    {
        const smp::ScopedHostedCpu cpu{2};
        CHECK(irqs.dispatch_vector(77, trap));
    }
    std::array<u64, smp::max_cpus> counts{};
    CHECK(irqs.sample(77, counts) == "test" && !counts[0] && counts[2] == 1 && irqs.handled_count(77) == 1);
}

void tree()
{
    Model model;
    auto& init = model.add(1, "init", 0);
    init.command_line = {'/', 'b', 'i', 'n', '/', 'i', 'n', 'i', 't', 0, '-', 'x', 0};
    init.command_line_size = 13;
    auto& shell = model.add(42, "a) b\nc", 1000);
    shell.state = 'R', shell.parent = 1, shell.cpu_ns = 1'239'999'999, shell.start_ns = 5'000'000'000,
    shell.threads = 3, shell.processor = 2;
    model.add(7, "gone", 1000).state = 'Z';
    model.add(3, "idle", 0).state = 'I';
    constant.attach(model.source());
    CHECK(text(at(constant, "stat"))
              .starts_with(
                  "cpu  180 0 54 2234 0 0 0 0 0 0\n"
                  "cpu0 150 0 50 1034 0 0 0 0 0 0\ncpu2 30 0 4 1200 0 0 0 0 0 0\n"
              ));
    CHECK(has(text(at(constant, "stat")), "\nctxt 99\nbtime 1700000000\nprocesses 7\nprocs_running 1\n"));
    CHECK(text(at(constant, "meminfo")).starts_with("MemTotal:          65536 kB\nMemFree:           40960 kB\n"));
    CHECK(text(at(constant, "uptime")) == "12.34 22.34\n");
    CHECK(text(at(constant, "loadavg")) == "0.00 0.00 0.00 1/3 42\n");
    CHECK(text(at(constant, "version")).starts_with("Linux version "));
    model.system.available = 1024;
    model.system.stalls = {123456, {234, 56, 10}};
    model.system.dirty_pages = 7;
    CHECK(has(text(at(constant, "meminfo")), "MemAvailable:          1 kB"));
    CHECK(has(text(at(constant, "vmstat")), "nr_dirty 7\n"));
    auto* pressure = at(constant, "pressure");
    CHECK(pressure && pressure->list().value().count == 1 && pressure->lookup("..") == &constant.root());
    CHECK(text(pressure->lookup("memory")) == "some avg10=2.34 avg60=0.56 avg300=0.10 total=123456\n");
    auto* adjustment = at(constant, "42", "oom_score_adj");
    CHECK(adjustment && text(adjustment) == "0\n");
    const auto adjust = [&](std::string_view value) { return adjustment->write(0, std::as_bytes(std::span{value})); };
    CHECK(adjust("-900\n") && text(adjustment) == "-900\n");
    model.self = 42;
    CHECK(!adjust("-901") && !adjust("-1001") && !adjust("+") && !adjust("12x"));
    CHECK(adjust("+1000") && adjust("-900") && text(adjustment) == "-900\n");
    shell.oom.killed = true;
    shell.oom.score = -37;
    CHECK(has(text(at(constant, "42", "status")), "ExitReason:\tout of memory\nOomPages:\t0\nOomScore:\t-37\n"));
    CHECK(
        text(at(constant, "self")) == "42" && at(constant, "self")->metadata().size == 2
        && at(constant, "self")->metadata().type == fs::NodeType::symlink
    );

    // The fields ps and top take by position, after the last parenthesis.
    const auto stat = text(at(constant, "42", "stat"));
    CHECK(stat.starts_with("42 (a) b\\nc) R 1 42 42 0 -1 0 0 0 0 0 123 0 0 0 20 0 3 0 500 102400 25 "));
    usize fields = 0;
    for (const char value : stat.substr(stat.rfind(')')))
    {
        fields += value == ' ';
    }
    CHECK(fields == 50 && stat.back() == '\n'); // 52 in all
    usize position = stat.rfind(')');
    for (usize field = 2; field < 39; ++field)
    {
        position = stat.find(' ', position + 1);
    }
    CHECK(stat.substr(position, 3) == " 2 "); // processor
    CHECK(text(at(constant, "42", "statm")) == "25 25 2 3 0 10 0\n");
    const auto status = text(at(constant, "42", "status"));
    CHECK(status.starts_with("Name:\ta) b\\nc\nState:\tR (running)\nTgid:\t42\nPid:\t42\nPPid:\t1\n"));
    CHECK(has(status, "\nUid:\t1000\t1000\t1000\t1000\n") && has(status, "\nVmRSS:\t     100 kB\nThreads:\t3\n"));
    CHECK(text(at(constant, "1", "cmdline")) == std::string("/bin/init\0-x\0", 13));
    CHECK(text(at(constant, "1", "comm")) == "init\n" && text(at(constant, "42", "cmdline")).empty());
    CHECK(
        !has(text(at(constant, "7", "status")), "VmSize")
        && has(text(at(constant, "3", "status")), "\nState:\tI (idle)\n")
    );
    model.remove(3);
    // Partial reads.
    auto part = at(constant, "uptime")->read(6, 2);
    CHECK(part && part.value().size == 2 && static_cast<char>(part.value().data[0]) == '2');
    CHECK(at(constant, "uptime")->read(100, 10).value().size == 0);

    // Strict names and absent files.
    for (const auto name : {"0", "01", "+1", "2", "42x", "", "99999999999999999999", "kcore"})
    {
        CHECK(!at(constant, name));
    }
    for (const auto name : {"mem", "cgroup", "sessionid", "oom_score"})
    {
        CHECK(!at(constant, "1", name));
    }
    const auto owner = at(constant, "42")->metadata();
    CHECK(owner.uid == 1000 && owner.mode == (fs::mode_directory | 0555) && at(constant, "stat")->metadata().size == 0);
    CHECK(at(constant, "42")->lookup("..") == &constant.root() && constant.root().lookup("..") == &constant.root());
    auto listing = constant.root().list();
    constexpr auto first = fs::ProcFileSystem::system_file_count + 1;
    CHECK(
        listing && listing.value().count == first + 3 && listing.value().entries[first].name.view() == "1"
        && listing.value().entries[first + 1].name.view() == "7"
        && listing.value().entries[first + 2].name.view() == "42"
        && listing.value().entries[first + 2].metadata.uid == 1000
    );
    CHECK(at(constant, "42")->list().value().count == fs::ProcFileSystem::pid_file_count);
    CHECK(has(text(at(constant, "cpuinfo")), "processor\t: 2"));
    auto* sys = at(constant, "sys");
    CHECK(sys && sys->list().value().count == 4);
    auto* conf = sys->lookup("net")->lookup("ipv6")->lookup("conf");
    auto* eth = conf->lookup("eth0");
    CHECK(eth && eth->lookup("..") == conf && eth->list().value().count == 3);
    CHECK(eth->directory_path(constant.root()).value().view() == "/sys/net/ipv6/conf/eth0");
    auto* disable = eth->lookup("disable_ipv6");
    auto* privacy = eth->lookup("use_tempaddr");
    auto* accept = eth->lookup("accept_ra");
    CHECK(text(disable) == "0\n" && text(privacy) == "2\n" && text(accept) == "1\n");
    auto set = [](auto* node, std::string_view input, usize offset = 0)
    { return node->write(offset, std::as_bytes(std::span{input})); };
    model.self = 1;
    CHECK(set(privacy, "-1\n") && text(privacy) == "-1\n");
    CHECK(set(accept, "0") && text(accept) == "0\n");
    CHECK(!set(accept, "1x") && !set(accept, "3") && !set(disable, "1", 1) && !set(privacy, "-2"));
    CHECK(!set(disable, "") && !set(disable, "100000000000000000000000000000000") && text(disable) == "0\n");
    CHECK(set(disable, "1\n") && !model.nic.config().ipv6);
    model.self = 42;
    CHECK(!set(disable, "0") && !set(privacy, "2") && !set(accept, "1") && text(disable) == "1\n");
    auto* mq = sys->lookup("fs")->lookup("mqueue");
    CHECK(mq && mq->lookup("..") == sys->lookup("fs") && mq->list().value().count == 8);
    CHECK(mq->directory_path(constant.root()).value().view() == "/sys/fs/mqueue");
    CHECK(text(mq->lookup("queues_max")) == "256\n" && text(mq->lookup("msg_max")) == "10\n");
    CHECK(text(mq->lookup("msgsize_max")) == "8192\n" && text(mq->lookup("msg_default")) == "10\n");
    CHECK(text(mq->lookup("msgsize_default")) == "8192\n" && text(mq->lookup("bytes_max")) == "8388608\n");
    CHECK(text(mq->lookup("user_default")) == "819200\n" && text(mq->lookup("waiters_max")) == "256\n");
    CHECK(!mq->lookup("msg_max")->write(0, {}));
    auto* random = sys->lookup("kernel")->lookup("random");
    CHECK(random && random->lookup("..") == sys->lookup("kernel"));
    CHECK(text(random->lookup("uuid")) != text(random->lookup("uuid")));
    auto id = text(random->lookup("boot_id"));
    CHECK(id.size() == 37 && id[14] == '4' && id == text(random->lookup("boot_id")));
    CHECK(text(sys->lookup("vm")->lookup("overcommit_memory")) == "0\n");
    unsigned index = 0;
    for (const auto name : {"maps", "limits", "environ", "auxv", "mountinfo"})
    {
        CHECK(text(at(constant, "42", name)) == "record " + std::to_string(index++));
    }
    model.self = 1;
    auto* exe = at(constant, "1", "exe");
    std::array<std::byte, 4> bytes{};
    CHECK(
        exe && exe->metadata().size == 9 && exe->metadata().type == fs::NodeType::symlink
        && exe->read_link(bytes).value() == 4
    );
    CHECK(text(exe) == "/bin/init" && std::string_view(reinterpret_cast<char*>(bytes.data()), 4) == "/bin");
    model.self = 42;
    CHECK(at(constant, "42", "exe")->read_link(bytes).status().code() == StatusCode::denied);
    auto* tasks = at(constant, "42", "task");
    CHECK(tasks && tasks->list().value().count == 3 && !tasks->lookup("43"));
    const auto next = tasks->next_directory_cookie(0, tasks->list().value().entries[0]);
    CHECK(next == 42 && tasks->list_from(next).value().entries[0].name.view() == "49");
    auto* worker = tasks->lookup("49");
    CHECK(worker && worker->directory_path(constant.root()).value().view() == "/42/task/49");
    CHECK(!worker->lookup("io") && !worker->lookup("cwd") && !worker->lookup("fdinfo"));
    CHECK(!worker->lookup("task") && text(worker->lookup("comm")) == "worker\n");
    CHECK(text(worker->lookup("stat")).starts_with("49 (worker)"));
    auto* status_file = worker->lookup("status");
    CHECK(status_file->retain() && has(text(status_file), "Tgid:\t42\nPid:\t49\n"));
    shell.threads = 1;
    CHECK(!tasks->lookup("49") && status_file->read(0, 1).status().code() == StatusCode::no_process);
    CHECK(status_file->release());
    auto* fds = at(constant, "42")->lookup("fd");
    CHECK(fds && fds->list().value().count == 2);
    CHECK(fds->list_from(1).value().entries[0].name.view() == "42");
    CHECK(!fds->lookup("01") && !fds->lookup("1") && text(fds->lookup("0")) == "/etc/test");
}

// More processes than a listing page, and than the spare nodes.
void many()
{
    static fs::ProcFileSystem proc;
    Model model;
    for (u64 pid = 1; pid <= sched::max_processes; ++pid)
    {
        model.add(pid * 3, "p", 0);
    }
    proc.attach(model.source());
    CHECK(!proc.root().list() && proc.root().list().status().code() == StatusCode::overflow);
    usize seen = 0;
    u64 last = 0;
    for (usize start = 0;;)
    {
        auto page = proc.root().list_from(start);
        CHECK(page);
        for (usize i = 0; i < page.value().count; ++i)
        {
            const auto& entry = page.value().entries[i];
            start = proc.root().next_directory_cookie(start, entry);
            if (const auto name = entry.name.view(); name[0] >= '1' && name[0] <= '9')
            {
                const u64 pid = std::stoull(std::string(name));
                CHECK(pid > last);
                last = pid, ++seen;
            }
        }
        if (page.value().count < fs::directory_listing_capacity)
        {
            break;
        }
    }
    CHECK(seen == sched::max_processes && last == 3 * sched::max_processes);
    // A held node keeps naming its ended process and is not given away.
    auto held = proc.root().lookup_child_retained("3");
    CHECK(held);
    auto* stat = held.value()->lookup("stat");
    CHECK(stat->retain() && held.value()->release());
    model.remove(3);
    CHECK(stat->read(0, 10).status().code() == StatusCode::no_process && !stat->query_metadata());
    CHECK(!at(proc, "3"));
    for (u64 pid = 2; pid <= sched::max_processes; ++pid)
    {
        CHECK(has(text(at(proc, std::to_string(pid * 3), "comm")), "p"));
    }
    for (u64 pid = 4000; pid < 4200; ++pid) // a long run of short processes
    {
        model.add(pid, "q", 0);
        CHECK(text(at(proc, std::to_string(pid), "comm")) == "q\n");
        model.remove(pid);
    }
    CHECK(stat->read(0, 10).status().code() == StatusCode::no_process);
    CHECK(stat->release() && !stat->release());
    CHECK(model.descriptions < 6000 && !model.system_reads);
}

struct Fixture
{
    fs::ProcFileSystem proc;
    sched::Scheduler scheduler;
    fs::VirtualFileSystem vfs;
    driver::ConsoleDriver console;
    posix::PosixService posix;

    explicit Fixture(Model& model)
    {
        CHECK(console.start() && posix.initialize(vfs, console, scheduler));
        CHECK(vfs.create({.credentials = {}}, "/proc", fs::NodeType::directory, 0555, 0, 0));
        proc.attach(model.source());
        CHECK(vfs.mount("/proc", proc.root()));
    }
};

template <posix::DirectoryPolicy Policy>
void listing_after_reap()
{
    Model model;
    for (u64 i = 0; i < 40; ++i)
    {
        model.add(1000 + 3 * i, "p", 0);
    }
    auto f = std::make_unique<Fixture>(model);
    auto pid = f->scheduler.create_process("reader", {});
    CHECK(pid && f->posix.activate(pid.value()));
    const auto fd = f->posix.open("/proc", posix::o_DIRECTORY);
    CHECK(fd);

    constexpr usize dots = Policy == posix::DirectoryPolicy::linux ? 2 : 0;
    constexpr usize fixed = 1 + fs::ProcFileSystem::system_file_count;
    usize seen = 0;
    auto read = [&](usize limit)
    {
        const auto result = f->posix.enumerate_directory<Policy>(
            fd.value(),
            [&](const fs::DirectoryEntry& entry, u64) -> Result<usize>
            {
                if (seen == limit)
                {
                    return usize{0};
                }
                if (seen >= dots + fixed)
                {
                    CHECK(entry.name.view() == std::to_string(1000 + 3 * (seen - dots - fixed)));
                }
                if (++seen == dots + fs::directory_listing_capacity)
                {
                    model.remove(1000); // Between provider pages of the same read.
                }
                return usize{1};
            }
        );
        CHECK(result);
        return result.value();
    };
    constexpr usize first = dots + fixed + 30;
    CHECK(read(first) == first);
    model.remove(1000 + 3 * 29); // The last PID returned by the short read.
    CHECK(read(~usize{0}) == 10);
    CHECK(read(~usize{0}) == 0);
    CHECK(f->posix.close(fd.value()));
}

usize opens()
{
    Model model;
    auto f = std::make_unique<Fixture>(model);
    const auto root = f->scheduler.create_process("root", {}), user = f->scheduler.create_process("user", {});
    CHECK(root && user);
    f->scheduler.find(user.value())->set_credentials({.uid = 1000, .gid = 1000, .euid = 1000, .egid = 1000});
    model.add(root.value(), "root", 0);
    model.add(user.value(), "user", 1000);
    usize refused = 0;
    for (const auto pid : {root.value(), user.value()})
    {
        CHECK(f->posix.activate(pid));
        model.self = pid;
        constexpr auto path6 = "/proc/sys/net/ipv6/conf/eth0/accept_ra";
        const auto change = f->posix.open(path6, posix::o_WRONLY | posix::o_TRUNC);
        if (pid == root.value())
        {
            CHECK(change);
            constexpr std::array<std::byte, 2> input{std::byte{'0'}, std::byte{'\n'}};
            CHECK(f->posix.write(change.value(), input));
            CHECK(f->posix.close(change.value()));
        }
        else
        {
            CHECK(!change && change.status().code() == StatusCode::denied);
        }
        const auto read6 = f->posix.open(path6, 0);
        std::array<std::byte, 2> data{};
        CHECK(read6 && f->posix.read(read6.value(), data).value() == 2 && data[0] == std::byte{'0'});
        CHECK(f->posix.close(read6.value()));
        // Everyone reads everyone's; nobody writes, root included.
        for (const auto other : {root.value(), user.value()})
        {
            const auto path = "/proc/" + std::to_string(other) + "/stat";
            CHECK(f->posix.open(path, 0, 0));
            const auto write = f->posix.open(path, 1, 0);
            CHECK(!write && write.status().code() == StatusCode::denied);
            ++refused;
        }
        const auto created = f->posix.open("/proc/new", 0101, 0644);
        CHECK(!created);
        ++refused;
        const auto self = f->posix.open("/proc/self/status", 0, 0);
        CHECK(self);
        std::array<std::byte, 512> bytes;
        const auto got = f->posix.read(self.value(), bytes);
        CHECK(
            got
            && has({reinterpret_cast<const char*>(bytes.data()), got.value()}, "\nPid:\t" + std::to_string(pid) + "\n")
        );
        std::array<std::byte, 8> link;
        const std::string prefix(4080, '/');
        const auto size = f->posix.readlinkat(-100, prefix + "/proc/self", link);
        CHECK(size && std::string(reinterpret_cast<const char*>(link.data()), size.value()) == std::to_string(pid));
        CHECK(f->posix.readlinkat(-100, "/proc/self/fd/42", link).value() == 8);
        CHECK(std::string_view(reinterpret_cast<const char*>(link.data()), 8) == "/etc/tes");
        const auto status = f->posix.stat(prefix + "/proc/self/stat");
        CHECK(f->posix.stat(prefix + "//proc/self/stat").status().code() == StatusCode::name_too_long);
        CHECK(status && status.value().uid == (pid == user.value() ? 1000u : 0u));
    }
    return refused;
}

u64 clock_now{};

// CPU time: charged when a thread leaves its CPU, the running part included.
void accounting()
{
    auto scheduler = std::make_unique<sched::Scheduler>();
    scheduler->set_accounting_clock([]() noexcept -> u64 { return clock_now; });
    clock_now = 1000;
    const auto a = scheduler->create_process("a", {}), b = scheduler->create_process("b", {});
    CHECK(a && b && scheduler->created_processes() == 2);
    auto &pa = *scheduler->find(a.value()), &pb = *scheduler->find(b.value());
    CHECK(pa.start_ns() == 1000 && scheduler->process_cpu_ns(pa) == 0);
    CHECK(scheduler->set_runnable(a.value()) && scheduler->set_runnable(b.value()));
    CHECK(scheduler->mark_on_cpu(a.value(), a.value(), 0));
    clock_now = 1100;
    scheduler->account_user_mode(sched::SchedulerState::UserEntry::begin);
    auto& cpu = smp::cpu_time[0];
    CHECK(cpu.sample([] { return u64{1200}; }).user == 100);
    clock_now = 1400;
    scheduler->account_user_mode(sched::SchedulerState::UserEntry::trapped);
    clock_now = 1500;
    CHECK(scheduler->process_cpu_ns(pa) == 500 && pa.cpu_ns() == 0 && scheduler->cpu_busy_ns(0) == 500);
    sched::block_traffic[0].reads += 4096;
    sched::block_traffic[0].writes += 512;
    sched::block_traffic[0].cancelled += 8192;
    CHECK(scheduler->clear_on_cpu(a.value(), a.value(), 0));
    CHECK(pa.io_totals().cancelled_write_bytes == 8192);
    CHECK(pa.io_totals().read_bytes == 4096 && pa.io_totals().write_bytes == 512);
    // An empty slot still runs system work. Only the actual wait is idle.
    using Mode = smp::CpuTime::Mode;
    const auto clock = [] { return clock_now; };
    clock_now = 1550;
    cpu.transition(Mode::idle, clock);
    clock_now = 1600;
    auto sample = cpu.sample(clock);
    CHECK(sample.user == 300 && sample.system == 1250 && sample.idle == 50);
    unsigned reads = 0;
    sample = cpu.sample(
        [&]
        {
            if (++reads == 1)
            {
                clock_now = 1650;
                cpu.transition(Mode::system, clock);
                clock_now = 1700;
            }
            return clock_now;
        }
    );
    CHECK(reads == 2 && sample.user == 300 && sample.system == 1300 && sample.idle == 100);
    CHECK(scheduler->cpu_usage(pa, 0).system == 200);
    smp::CpuTime secondary;
    secondary.transition(Mode::system, [] { return u64{100}; });
    secondary.transition(Mode::offline, [] { return u64{200}; });
    secondary.transition(Mode::system, [] { return u64{500}; });
    CHECK(secondary.sample([] { return u64{600}; }).system == 200);
    CHECK(scheduler->process_cpu_ns(pa) == 500 && pa.cpu_ns() == 500 && scheduler->cpu_busy_ns(0) == 500);
    CHECK(scheduler->mark_on_cpu(b.value(), b.value(), 0));
    CHECK(scheduler->cpu_slot(0).times.read().dispatches == 2);
    CHECK(scheduler->total_dispatches() == 2 && scheduler->cpu_stats(0).dispatches == 2);
    sched::CpuTimes counts;
    counts.write({123, 456, 0xffffffff, 0xfffffffe});
    counts.dispatch(true, 789);
    counts.dispatch(true, 999);
    const auto dispatch = counts.read();
    CHECK(dispatch.since_ns == 999 && dispatch.busy_ns == 456);
    CHECK(dispatch.dispatches == 0x100000001 && dispatch.busy_dispatches == 0x100000000);
    // A refused entry closes the CPU mode without charging process user time.
    clock_now = 1720;
    scheduler->account_user_mode(sched::SchedulerState::UserEntry::begin);
    clock_now = 1770;
    scheduler->account_user_mode(sched::SchedulerState::UserEntry::refused);
    clock_now = 1800;
    sample = cpu.sample(clock);
    CHECK(sample.user == 350 && sample.system == 1350 && sample.idle == 100);
    const auto refused = scheduler->cpu_usage(pb, 0);
    CHECK(refused.user == 0 && refused.system == 100);
    CHECK(
        scheduler->process_cpu_ns(pa) == 500 && scheduler->process_cpu_ns(pb) == 100 && scheduler->cpu_busy_ns(0) == 600
    );
    // The sampled CPU closes its slice while the reader is taking the clock.
    static sched::Scheduler* closing;
    closing = scheduler.get();
    scheduler->set_accounting_clock(
        []() noexcept
        {
            if (auto* owner = closing)
            {
                closing = nullptr;
                clock_now = 1810;
                owner->put_prev(0);
                clock_now = 2050;
            }
            return clock_now;
        }
    );
    const auto closed = scheduler->cpu_time(0);
    CHECK(closed.busy_ns == 610 && closed.idle_ns == 1440);
    CHECK(scheduler->cpu_busy_ns(0) == 610);
    // An idle reader overlaps a new dispatch and retries against the open slice.
    static sched::Scheduler* starting;
    static const auto next = a.value();
    starting = scheduler.get();
    scheduler->set_accounting_clock(
        []() noexcept
        {
            if (auto* owner = starting)
            {
                starting = nullptr;
                clock_now = 2060;
                CHECK(owner->mark_on_cpu(next, next, 0));
                clock_now = 2100;
            }
            return clock_now;
        }
    );
    const auto running = scheduler->cpu_time(0);
    CHECK(running.busy_ns == 650 && running.idle_ns == 1450);
    scheduler->put_prev(0);
    // A slice dispatched before clock setup has no measured start to fold.
    scheduler->set_accounting_clock(nullptr);
    CHECK(scheduler->mark_on_cpu(b.value(), b.value(), 0));
    scheduler->set_accounting_clock([]() noexcept { return clock_now; });
    clock_now = 2200;
    CHECK(scheduler->cpu_time(0).idle_ns == 1550);
    scheduler->put_prev(0);
    CHECK(scheduler->cpu_time(0).idle_ns == 1550);
    CHECK(scheduler->total_dispatches() == 4);
    CHECK(scheduler->cpu_stats(0).dispatches == 4);
    CHECK(scheduler->cpu_slot(0).times.read().current.pid == 0);
    auto user = scheduler->create_user_process("worker", {.mode = arch::PrivilegeMode::user});
    CHECK(user && scheduler->set_runnable(user.value()));
    scheduler->sample_load(5'000'000'000);
    const auto average = scheduler->load_average();
    CHECK(average[0] > average[1] && average[1] > average[2] && average[2]);
    auto tid = scheduler->create_thread(user.value(), {.mode = arch::PrivilegeMode::user});
    CHECK(tid);
    auto* group = scheduler->find(user.value());
    scheduler->find_thread(user.value(), tid.value())->io.complete(true, 5);
    CHECK(group->io_totals().wchar == 5);
    CHECK(scheduler->exit_thread(user.value(), tid.value()));
    auto next_worker = scheduler->create_thread(user.value(), {.mode = arch::PrivilegeMode::user});
    CHECK(next_worker && group->io_totals().wchar == 5);
    scheduler->find_thread(user.value(), next_worker.value())->io.complete(false, 7);
    CHECK(group->io_totals().rchar == 7);
    pa.set_command("/usr/bin/a-program-with-a-long-name", std::string_view("one\0two\0", 8));
    CHECK(pa.executable() == "/usr/bin/a-program-with-a-long-name");
    CHECK(pa.command_name() == "a-program-with-" && pa.command_line() == std::string_view("one\0two\0", 8));
    // A script runs its interpreter's image under its own name.
    pa.set_command("/bin/sh", std::string_view("/bin/sh\0/usr/bin/tool\0", 22), "/usr/bin/tool");
    CHECK(pa.executable() == "/bin/sh" && pa.command_name() == "tool");
    const std::string longer(300, 'x');
    pa.set_command("plain", longer);
    CHECK(pa.executable().empty());
    CHECK(pa.command_name() == "plain" && pa.command_line().size() == 128 && pa.command_line().back() == '\0');
}
} // namespace

int main()
{
    tree();
    watch_profile<lu::Profile::i386>();
    watch_profile<lu::Profile::x86_64>();
    watch_profile<lu::Profile::aarch64>();
    watch_profile<lu::Profile::arm32>();
    watch_profile<lu::Profile::rv64>();
    watch_profile<lu::Profile::rv32>();
    watch_profile<lu::Profile::loongarch64>();
    watch_profile<lu::Profile::mips>();
    watch_profile<lu::Profile::mips64>();
    watch_profile<lu::Profile::ppc>();
    system_files();
    many();
    listing_after_reap<posix::DirectoryPolicy::native>();
    listing_after_reap<posix::DirectoryPolicy::linux>();
    const usize refused = opens();
    accounting();
    std::printf("PROCFS_MODEL_PASS checks=%zu refused_opens=%zu listed=1024 constinit=1 guest=0\n", checks, refused);
}
