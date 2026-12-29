// procfs (docs/modules/procfs.md) with a model source and the kernel's real
// scheduler accounting: the tree, the text ps, top and a task manager parse,
// modes and owners through the actual PosixService as root and uid 1000,
// descriptors that outlive their process, more processes than one listing,
// and CPU time on a stepped clock. Hosted model only; no guest claim.
#include "../../src/smp/cpu_time.hpp"
#include "ok/fs/procfs.hpp"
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
    usize count{};
    u64 self{1};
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
            .resident_pages = 25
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
                        out = model.processes[i];
                        return true;
                    }
                }
                return false;
            },
            .system = [](void* context) { return static_cast<Model*>(context)->system; },
            .self = [](void* context) { return static_cast<Model*>(context)->self; },
            .descriptor = [](void*, u64, i32 start, FixedString<96>& path) -> Result<i32>
            {
                if (start > 42)
                {
                    return i32{-1};
                }
                static_cast<void>(path.assign("/etc/test"));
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
            .machine = "test"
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
    model.self = 42;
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
    CHECK(text(at(constant, "42", "statm")) == "25 25 0 0 0 25 0\n");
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
    for (const auto name : {"mem", "cwd", "root"})
    {
        CHECK(!at(constant, "1", name));
    }
    const auto owner = at(constant, "42")->metadata();
    CHECK(owner.uid == 1000 && owner.mode == (fs::mode_directory | 0555) && at(constant, "stat")->metadata().size == 0);
    CHECK(at(constant, "42")->lookup("..") == &constant.root() && constant.root().lookup("..") == &constant.root());
    auto listing = constant.root().list();
    CHECK(
        listing && listing.value().count == 11 && listing.value().entries[8].name.view() == "1"
        && listing.value().entries[9].name.view() == "7" && listing.value().entries[10].name.view() == "42"
        && listing.value().entries[10].metadata.uid == 1000
    );
    CHECK(at(constant, "42")->list().value().count == 13);
    CHECK(has(text(at(constant, "cpuinfo")), "processor\t: 2"));
    auto* sys = at(constant, "sys");
    CHECK(sys && sys->list().value().count == 2);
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
    auto* exe = at(constant, "1", "exe");
    std::array<std::byte, 4> bytes{};
    CHECK(
        exe && exe->metadata().size == 9 && exe->metadata().type == fs::NodeType::symlink
        && exe->read_link(bytes).value() == 4
    );
    CHECK(text(exe) == "/bin/init" && std::string_view(reinterpret_cast<char*>(bytes.data()), 4) == "/bin");
    CHECK(at(constant, "42", "exe")->read_link(bytes).status().code() == StatusCode::denied);
    auto* tasks = at(constant, "42", "task");
    CHECK(tasks && tasks->list().value().count == 3 && !tasks->lookup("43"));
    const auto next = tasks->next_directory_cookie(0, tasks->list().value().entries[0]);
    CHECK(next == 42 && tasks->list_from(next).value().entries[0].name.view() == "49");
    auto* worker = tasks->lookup("49");
    CHECK(worker && worker->directory_path(constant.root()).value().view() == "/42/task/49");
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
    CHECK(scheduler->clear_on_cpu(a.value(), a.value(), 0));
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
    many();
    listing_after_reap<posix::DirectoryPolicy::native>();
    listing_after_reap<posix::DirectoryPolicy::linux>();
    const usize refused = opens();
    accounting();
    std::printf("PROCFS_MODEL_PASS checks=%zu refused_opens=%zu listed=1024 constinit=1 guest=0\n", checks, refused);
}
