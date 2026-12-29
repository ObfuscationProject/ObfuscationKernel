#pragma once

#include "ok/fs/vfs.hpp"
#include "ok/memory/pressure.hpp"
#include "ok/smp/gate.hpp"

#include <array>
#include <span>
#include <string_view>
#include <utility>

namespace ok::fs
{
// The process part of Linux procfs (docs/modules/procfs.md): what ps, top,
// pidof, uptime and a task manager read. Where it is mounted (normally
// /proc) is distribution policy; the tree is
//
//   stat, meminfo, uptime, loadavg, version, vmstat, pressure/memory   0444, root
//   self                                      a symlink to the reader's PID
//   PID/                                      0555, the process's effective IDs
//   PID/{stat, statm, status, cmdline, comm}  0444, likewise
//   PID/oom_score_adj                         0644, checked again at write
//
// Everyone may list every process and read these files, as on Linux without
// hidepid. The source restricts PID/fd to matching credentials or root. environ, maps, mem,
// cwd, root and exe do not exist, and the addresses in stat are zero.

struct ProcProcess
{
    u64 pid{}, parent{}, group{}, session{};
    char state{'S'}; // R running, S sleeping, T stopped, Z zombie
    bool kernel{};   // no user memory; no command line
    user::Credentials credentials{};
    FixedString<16> name{};
    std::array<char, 128> command_line{};
    usize command_line_size{};
    u32 threads{}, processor{};
    i8 nice{};
    u64 cpu_ns{}, start_ns{};
    u64 virtual_pages{}, resident_pages{};
    memory::OomPolicy oom{};
};

struct ProcSystem
{
    u64 uptime_ns{}, boot_epoch_seconds{};
    u64 total_memory{}, free_memory{}, page_size{4096};
    u64 switches{}, created_processes{}, last_pid{};
    u32 processes{}, running{}, blocked{};
    u32 online_cpus{}; // mask

    struct Times
    {
        u64 user{}, system{}, idle{};
    };

    std::array<Times, smp::max_cpus> times{};
    u64 available{}, cached{}, dirty{}, stolen{}, packed{}, zero{}, bins{}, restored{}, kills{}, scanned{};
    memory::StallSample stalls{};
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
    Result<i32> (*descriptor)(void*, u64 pid, i32 start, FixedString<96>& target){};
    Status (*adjust)(void*, u64 pid, i32 value){};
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
        vmstat,
        pressure,
        memory,
        self,
        pid,
        pid_stat,
        pid_statm,
        pid_status,
        pid_cmdline,
        pid_comm,
        oom_adj,
        fd,
        link
    };
    static constexpr usize system_file_count = 7, pid_file_count = 7;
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
            return kind_ == Kind::root || kind_ == Kind::pressure || kind_ == Kind::pid || kind_ == Kind::fd;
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
        u32 references{};
    };

    struct Entry
    {
        u64 pid{};
        u32 references{};
        FixedString<21> name{};
        ProcNode directory{};
        std::array<ProcNode, pid_file_count> files{};
    };
    friend class ProcNode;

    template <usize... Index>
    constexpr explicit ProcFileSystem(std::index_sequence<Index...>)
        : root_(*this, Kind::root)
        , self_(*this, Kind::self)
        , memory_(*this, Kind::memory)
        , system_{ProcNode{*this, Kind::stat}, ProcNode{*this, Kind::meminfo}, ProcNode{*this, Kind::uptime}, ProcNode{*this, Kind::loadavg}, ProcNode{*this, Kind::version}, ProcNode{*this, Kind::vmstat}, ProcNode{*this, Kind::pressure}}
        , entries_{make_entry(static_cast<u16>(Index))...}
    {
    }

    constexpr Entry make_entry(u16 index)
    {
        return Entry{
            .directory = ProcNode{*this, Kind::pid, index},
            .files = {
                ProcNode{*this, Kind::pid_stat, index},
                ProcNode{*this, Kind::pid_statm, index},
                ProcNode{*this, Kind::pid_status, index},
                ProcNode{*this, Kind::pid_cmdline, index},
                ProcNode{*this, Kind::pid_comm, index},
                ProcNode{*this, Kind::oom_adj, index},
                ProcNode{*this, Kind::fd, index}
            }
        };
    }

    // The entry of a live process, taking an unused one for a new PID. The
    // gate is held: path walks run without the kernel lock, on any CPU.
    [[nodiscard]] Entry* entry_of(u64 pid);
    [[nodiscard]] Metadata metadata_of(Kind kind, u64 pid, const ProcProcess* process) const;

    Result<FixedString<96>> target(u16 entry, i32 fd) const;
    std::array<Link, entry_count> links_{};
    ProcSource source_{};
    // Which PID an entry names, and its references. A retained entry keeps its PID.
    smp::ServingGate<smp::LockRank::fs_provider> gate_{};
    ProcNode root_, self_, memory_;
    std::array<ProcNode, system_file_count> system_;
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
