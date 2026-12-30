#pragma once

#include "ok/fs/vfs.hpp"
#include "ok/memory/pressure.hpp"
#include "ok/sched/io_accounting.hpp"
#include "ok/smp/gate.hpp"

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace ok::fs
{
// Retained nodes bind both task identity and executable image.
enum class ProcSample : u8
{
    identity,
    command,
    memory,
    io
};

struct ProcDescriptor
{
    PathString target{};
    u64 position{}, inode{}, mount{}, installation{};
    u32 flags{};
    u64 event_count{}, timer_ticks{}, interval{}, remaining{};
    u32 event_id{}, pid{};
    i32 clock{-1};
    bool semaphore{}, signal{}, wall{}, reaped{};
    std::array<u64, 2> mask{};
};

struct ProcWatch
{
    i32 fd{};
    u32 events{};
    u64 data{}, inode{}, position{};
};

struct ProcSocket
{
    u64 inode{}, tx{}, rx{}, references{};
    u32 uid{}, state{}, retransmits{};
    std::array<u32, 4> local{}, peer{};
    u16 port{}, remote{};
    FixedString<109> path{};
    bool datagram{}, listening{};
};

struct ProcInterface
{
    u64 received{}, sent{}, rx_bytes{}, tx_bytes{}, dropped{}, tx_dropped{}, multicast{}, tx_errors{};
    bool present{};
};

struct ProcProcess
{
    u64 pid{}, parent{}, group{}, session{}, tid{};
    char state{'S'}; // R running, S sleeping, T stopped, Z zombie
    bool kernel{};   // no user memory; no command line
    user::Credentials credentials{};
    FixedString<16> name{};
    std::array<char, 128> command_line{};
    usize command_line_size{};
    u32 threads{}, processor{};
    i8 nice{};
    u64 cpu_ns{}, start_ns{};
    u64 virtual_pages{}, resident_pages{}, shared_pages{}, text_pages{}, data_pages{};
    u64 image{}, system_ns{}, child_user_ns{}, child_system_ns{};
    u64 first{}, last{};
    sched::IoTotals io{};
    bool inspect{};
    memory::OomPolicy oom{};
};

struct ProcSystem
{
    u64 uptime_ns{}, boot_epoch_seconds{};
    u64 total_memory{}, free_memory{}, page_size{4096};
    u64 switches{}, created_processes{}, last_pid{};
    u32 processes{}, running{};
    u32 online_cpus{};         // mask
    std::array<u32, 3> load{}; // hundredths
    u64 cached_pages{}, dirty_pages{};
    bool clock_known{true};

    struct Times
    {
        u64 user{}, system{}, idle{};
    };

    std::array<Times, smp::max_cpus> times{};
    u64 available{}, stolen{}, packed{}, zero{}, bins{}, restored{}, kills{}, scanned{};
    memory::StallSample stalls{};
};

// Formats a whole file and keeps the bytes a read asked for.
class ProcText final
{
public:
    ProcText(FileBuffer& out, usize offset, usize count)
        : out_(out)
        , offset_(offset)
        , end_(count > out.data.size() ? out.data.size() : count)
    {
    }

    ProcText& put(char value)
    {
        if (at_ >= offset_ && out_.size < end_)
        {
            out_.data[out_.size++] = static_cast<std::byte>(value);
        }
        ++at_;
        return *this;
    }

    ProcText& put(std::string_view text)
    {
        for (const char value : text)
        {
            put(value);
        }
        return *this;
    }

    ProcText& number(u64 value, usize width = 0, char fill = ' ')
    {
        char digits[20];
        usize count = 0;
        do
        {
            digits[count++] = static_cast<char>('0' + value % 10);
        } while ((value /= 10) != 0);
        for (usize i = count; i < width; ++i)
        {
            put(fill);
        }
        while (count)
        {
            put(digits[--count]);
        }
        return *this;
    }

    ProcText& base(u64 value, usize width = 1, u32 radix = 16)
    {
        char digits[22];
        usize count = 0;
        do
        {
            digits[count++] = "0123456789ABCDEF"[value % radix];
        } while ((value /= radix));
        while (width > count)
        {
            put('0');
            --width;
        }
        while (count)
        {
            put(digits[--count]);
        }
        return *this;
    }

    bool full() const
    {
        return out_.size == end_;
    }

    // A name set by its process: controls and the escape character are not
    // printed raw (they would forge lines of status), as on Linux.
    ProcText& name(std::string_view text)
    {
        for (const char value : text)
        {
            if (value == '\\')
            {
                put("\\\\");
            }
            else if (value == '\n')
            {
                put("\\n");
            }
            else
            {
                put(static_cast<unsigned char>(value) < 0x20 || value == 0x7f ? '?' : value);
            }
        }
        return *this;
    }

    ProcText& hex(u64 value, usize width)
    {
        while (width)
        {
            put("0123456789abcdef"[(value >> (4 * --width)) & 15]);
        }
        return *this;
    }

    usize offset() const
    {
        return offset_;
    }

    usize capacity() const
    {
        return end_;
    }

    std::span<std::byte> buffer()
    {
        return {out_.data.data(), end_};
    }

    void size(usize length)
    {
        out_.size = length;
    }

private:
    FileBuffer& out_;
    usize offset_, end_, at_{};
};

enum class ProcDetail : u8
{
    maps,
    limits,
    environ,
    auxv,
    mountinfo,
    smaps
};

// Where the facts come from: the kernel (kernel_proc_source), or a hosted
// model. Called with or without the kernel lock, and under the file system's
// gate: the source takes what its records need.
struct ProcSource
{
    void* context{};
    // The PIDs above `after`, ascending, as many as fit.
    usize (*pids)(void* context, u64 after, std::span<u64> out){};
    bool (*process)(void* context, u64 pid, ProcProcess& out){};
    ProcSystem (*system)(void* context){};
    u64 (*self)(void* context){};
    // First open descriptor at or above start, or -1 at the end.
    Result<i32> (*descriptor)(void*, u64 pid, i32 start, ProcDescriptor& out){};
    Result<PathString> (*executable)(void*, u64 pid){};
    // First live thread strictly above after, in the named process.
    bool (*task)(void*, u64 pid, u64 after, ProcProcess& out){};
    Status (*detail)(void*, u64, ProcDetail, ProcText&){};
    Result<usize> (*random)(void*, std::span<std::byte>){};
    std::string_view machine{};
    Status (*adjust)(void*, u64 pid, u64 image, i32 value){};
    bool (*sample)(void*, u64 pid, ProcProcess&, ProcSample){};
    Result<PathString> (*cwd)(void*, u64 pid){};
    Result<u32> (*watch)(void*, u64 pid, i32 fd, u64 installation, u32 cursor, ProcWatch&){};
    Status (*mount)(void*, u32, MountSnapshot&){};
    Result<u32> (*socket)(void*, std::string_view, u32 cursor, ProcSocket&){};
    ProcInterface (*interface)(void*){};
    std::string_view (*hostname)(void*){};
    std::string_view (*interrupt)(void*, u16, std::span<u64>){};
    u64 page_size{4096};
    Result<i32> (*ipv6_conf)(void*, std::string_view, std::optional<i32>){};
};

class ProcFileSystem final
{
public:
    enum class Kind : u8
    {
        root,
        stat,
        meminfo,
        uptime,
        loadavg,
        version,
        cpuinfo,
        vmstat,
        pressure,
        interrupts,
        mounts,
        filesystems,
        net,
        sysvipc,
        sys,
        kernel,
        vm,
        random,
        sys_net,
        ipv6,
        conf,
        eth0,
        sys_fs,
        mqueue,
        disable_ipv6,
        use_tempaddr,
        accept_ra,
        mq_queues_max,
        mq_msg_max,
        mq_msgsize_max,
        mq_msg_default,
        mq_msgsize_default,
        mq_bytes_max,
        mq_user_default,
        mq_waiters_max,
        overcommit,
        uuid,
        boot_id,
        pid_max,
        hostname,
        ostype,
        osrelease,
        kernel_version,
        domainname,
        shmmax,
        shmall,
        shmmni,
        sem_limits,
        msgmax,
        msgmnb,
        msgmni,
        ipc_shm,
        ipc_sem,
        ipc_msg,
        memory,
        dev,
        tcp,
        tcp6,
        udp,
        unix_sockets,
        self,
        pid,
        pid_stat,
        pid_statm,
        pid_status,
        pid_cmdline,
        pid_comm,
        exe,
        task,
        fd,
        fdinfo,
        cwd,
        process_root,
        io,
        smaps_rollup,
        wchan,
        maps,
        limits,
        environ,
        auxv,
        mountinfo,
        smaps,
        oom_adj,
        link,
        info
    };
    static constexpr usize system_file_count = static_cast<usize>(Kind::sys),
                           control_count = static_cast<usize>(Kind::self) - static_cast<usize>(Kind::kernel),
                           pid_file_count = static_cast<usize>(Kind::link) - static_cast<usize>(Kind::pid_stat);
    // Directory pagination is independent of the node cache. PIDs are not
    // reused, so such a descriptor reads ESRCH, never another process.
    static constexpr usize entry_count = 80;
    // Clock ticks per second of the times (Linux USER_HZ).
    static constexpr u64 user_hz = 100;

    constexpr ProcFileSystem()
        : ProcFileSystem(std::make_index_sequence<entry_count>{})
    {
    }

    ProcFileSystem(const ProcFileSystem&) = delete;
    ProcFileSystem& operator=(const ProcFileSystem&) = delete;

    void attach(const ProcSource& source)
    {
        source_ = source;
    }

    [[nodiscard]] Node& root()
    {
        return root_;
    }

private:
    class ProcNode final : public Node
    {
    public:
        constexpr ProcNode() = default;

        constexpr ProcNode(ProcFileSystem& owner, Kind kind, u16 entry = 0)
            : owner_(&owner)
            , kind_(kind)
            , entry_(entry)
        {
        }

        std::string_view name() const override;
        Metadata metadata() const override;
        Result<Metadata> query_metadata() const override;
        Result<FileBuffer> read(usize offset, usize count) const override;
        Result<usize> read_link(std::span<std::byte> out) const override;

        Status write(usize offset, std::span<const std::byte> bytes) override;

        Status truncate(usize) override
        {
            return Status::success();
        }

        bool concurrent_io() const override
        {
            return kind_ != Kind::hostname;
        }

        Status retain() override;
        Status release() override;
        Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;
        Result<DirectoryListing> list_from(
            usize start,
            DirectoryReadIntent = DirectoryReadIntent::access
        ) const override;
        usize next_directory_cookie(usize current, const DirectoryEntry& entry) const override;

        const void* filesystem_identity() const override
        {
            return owner_;
        }

        Result<PathString> directory_path(const Node& root) const override;
        ControlNode control_node() const override;
        Node* lookup(std::string_view child) override;
        Result<Node*> lookup_child_retained(std::string_view child) override;

        Status create(std::string_view, NodeType) override
        {
            return fixed();
        }

        Result<Node*> create_child(std::string_view, const InitialNodeAttributes&) override
        {
            return fixed();
        }

        Status create_symlink(std::string_view, std::string_view, u32, u32) override
        {
            return fixed();
        }

        Status chmod(u32) override
        {
            return Status::permission("procfs nodes are fixed");
        }

        Status chown(u32, u32) override
        {
            return Status::permission("procfs nodes are fixed");
        }

    private:
        Node* find(std::string_view child); // the gate held

        static Status fixed()
        {
            return Status::not_found("procfs directories are fixed");
        }

        [[nodiscard]] bool directory() const
        {
            return kind_ == Kind::root || kind_ == Kind::pid || kind_ == Kind::task || kind_ == Kind::fd
                   || kind_ == Kind::fdinfo || kind_ == Kind::net || kind_ == Kind::sysvipc || kind_ == Kind::sys
                   || (kind_ >= Kind::kernel && kind_ <= Kind::mqueue) || kind_ == Kind::pressure;
        }

        ProcFileSystem* owner_{};
        Kind kind_{Kind::root};
        u16 entry_{};
        friend class ProcFileSystem;
        u16 link_{};
    };

    struct Link
    {
        ProcNode node{};
        FixedString<21> name{};
        i32 fd{};
        u64 installation{};
        u32 references{};
    };

    struct Entry
    {
        u64 pid{}, tid{}, image{};
        u32 references{};
        bool zombie{};
        FixedString<21> name{};
        ProcNode directory{};
        std::array<ProcNode, pid_file_count> files{};
    };
    friend class ProcNode;

    template <usize Count>
    constexpr std::array<ProcNode, Count> nodes(Kind start, u16 index = 0)
    {
        std::array<ProcNode, Count> result{};
        for (usize i = 0; i < Count; ++i)
        {
            auto& node = result[i];
            node.owner_ = this;
            node.kind_ = static_cast<Kind>(static_cast<usize>(start) + i);
            node.entry_ = index;
        }
        return result;
    }

    template <usize... Index>
    constexpr explicit ProcFileSystem(std::index_sequence<Index...>)
        : root_(*this, Kind::root)
        , self_(*this, Kind::self)
        , system_(nodes<system_file_count>(Kind::stat))
        , controls_(nodes<control_count>(Kind::kernel))
        , entries_{Entry{
              .directory = ProcNode{*this, Kind::pid, Index},
              .files = nodes<pid_file_count>(Kind::pid_stat, Index)
          }...}
    {
    }

    // The entry of a live process, taking an unused one for a new PID. The
    // gate is held: path walks run without the kernel lock, on any CPU.
    [[nodiscard]] Entry* entry_of(u64 pid, u64 image, bool zombie, u64 tid = 0);
    [[nodiscard]] bool describe(const Entry& entry, ProcProcess& out, ProcSample sample = ProcSample::identity) const;
    [[nodiscard]] bool sample(u64 pid, ProcProcess& out, ProcSample what = ProcSample::identity) const;
    Result<PathString> path(const Entry& entry, Kind kind) const;
    [[nodiscard]] Metadata metadata_of(Kind kind, u64 pid, const ProcProcess* process) const;

    Result<ProcDescriptor> target(u16 entry, i32 fd, u64 installation = 0) const;
    std::array<Link, entry_count> links_{};
    ProcSource source_{};
    // Which PID an entry names, and its references. A retained entry keeps its PID.
    smp::ServingGate<smp::LockRank::fs_provider> gate_{};
    ProcNode root_, self_;
    std::array<ProcNode, system_file_count> system_;
    std::array<ProcNode, control_count> controls_;
    std::array<std::byte, 16> boot_id_{};
    // The first reader claims the ID. i386 has an exchange but no compare-exchange.
    std::atomic<bool> boot_claimed_{}, boot_ready_{};
    std::array<Entry, entry_count> entries_;
};
} // namespace ok::fs

namespace ok
{
class Kernel;
// The running kernel's processes, CPUs and memory.
[[nodiscard]] fs::ProcSource kernel_proc_source(Kernel& kernel);
// The provider over them. It is attached before ok_boot_filesystem, which
// mounts its root.
extern constinit fs::ProcFileSystem kernel_procfs;
} // namespace ok
