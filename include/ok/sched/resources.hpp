#pragma once
#include "ok/arch/bytes.hpp"
#include "ok/arch/execution.hpp"
#include "ok/core/fixed.hpp"
#include "ok/core/lowest_bit.hpp"
#include "ok/core/path.hpp"
#include "ok/fs/control_node.hpp"
#include "ok/fs/notice.hpp"
#include "ok/fs/terminal_node.hpp"
#include "ok/memory/memory.hpp"
#include "ok/net/tcp_stream_handle.hpp"
#include "ok/sched/desktop_objects.hpp"
#include "ok/sched/file_limits.hpp"
#include "ok/sched/module_file_handle.hpp"
#include "ok/sched/mqueue_limits.hpp"
#include "ok/sched/raw_pty_transport.hpp"
#include "ok/smp/gate.hpp"
#include "ok/user/native_mapping_pages.hpp"
#include "ok/user/native_shared_file_handle.hpp"

#include <array>
#include <atomic>

namespace ok::fs
{
class Node;
} // namespace ok::fs

namespace ok::sched
{
// A single surviving init may own every other process in the bounded table.
inline constexpr usize max_process_children = 1024;
// Distinct VM areas per process (contiguous runs of mapped pages with one
// access and sharing). A dynamically linked program holds its image, the musl
// loader, RELRO splits, the heap, dlopen'ed objects and, per thread, a stack
// and its guard page; a compositor adds client pools and shared buffers.
// munmap in the middle of an area needs one more, and a program cannot recover
// when that is refused.
inline constexpr usize max_memory_areas = 4096;
inline constexpr usize max_elf_load_segments = 8;

struct SignalState
{
    u64 pending{0};
    u64 blocked{0};
};

struct ProcessGroup
{
    u64 id{0};
};

struct Session
{
    u64 id{0};
};

// The system-wide tables of open files. The desktop with one terminal, Settings
// and the lock screen peaks at 66 descriptions, 24 endpoints and 18 stream
// buffers; every further client adds a connection, two of each.
inline constexpr usize max_open_descriptions = 4096;
inline constexpr u16 invalid_description = 0xffffu;

inline constexpr usize max_unix_endpoints = 512;
// The cap of listen()'s backlog. A queued connection holds two stream buffers.
inline constexpr usize max_unix_backlog = 16;

struct UnixEndpointHandle
{
    u16 slot{invalid_description};
    u64 generation{};

    [[nodiscard]] explicit operator bool() const
    {
        return slot < max_unix_endpoints && generation;
    }

    bool operator==(const UnixEndpointHandle&) const = default;
};

struct UnixPeerCredentials
{
    u64 pid{};
    u32 uid{}, gid{};
    bool operator==(const UnixPeerCredentials&) const = default;
};

using UnixName = FixedString<109>;

struct UnixOptions
{
    u32 send_buffer{212992}, receive_buffer{212992};
    bool pass_credentials{};
    bool reuse_address{}; // Remembered; a pathname is never reused.
};

struct UnixSocketReadiness
{
    bool listening{}, readable{}, writable{}, hangup{}, error{};
    u16 incoming{invalid_description}, outgoing{invalid_description};
};

inline constexpr u64 socket_inode_base = 0x0a120000;
struct OpenFileDescription;

struct FileDescriptor
{
    bool used{false};
    bool close_on_exec{false};
    u16 description{invalid_description};
    OpenFileDescription* open{}; // The installed reference keeps this page alive.
    u64 reservation{0};
    u64 installation{0}; // Shared scheduler token; close/reinstall never inherits authority.
};

// One word shared across fork. Readers need a coherent value, including
// where the position lock cannot nest (pipe, terminal and network paths).
class DescriptionFlags
{
public:
    constexpr DescriptionFlags(u32 value = 0)
        : value_(value)
    {
    }

    DescriptionFlags(const DescriptionFlags& other)
        : DescriptionFlags(other.snapshot())
    {
    }

    DescriptionFlags& operator=(const DescriptionFlags& other)
    {
        value_.store(other.snapshot(), std::memory_order_relaxed);
        return *this;
    }

    [[nodiscard]] u32 snapshot() const
    {
        return value_.load(std::memory_order_relaxed);
    }

    operator u32() const
    {
        return snapshot();
    }

    void update(u32 mask, u32 bits)
    {
        auto old = snapshot();
#if defined(OK_ARCH_TARGET_I386) && !defined(OK_ARCH_SMP_START)
        // No CMPXCHG on this profile: it runs one CPU, and kernel code runs
        // with interrupts masked, so nothing comes between load and store.
        value_.store((old & ~mask) | (bits & mask), std::memory_order_relaxed);
#else
        while (!value_.compare_exchange_weak(old, (old & ~mask) | (bits & mask), std::memory_order_relaxed))
        {
        }
#endif
    }

    void operator|=(u32 bits)
    {
        update(bits, bits);
    }

    void operator&=(u32 bits)
    {
        update(~bits, 0);
    }

private:
    std::atomic<u32> value_;
};

struct RouteDump
{
    u32 sequence{};
    u16 type{};
    u8 family{};
    bool socket{};
    u32 port{}, groups{};
    static constexpr u32 supported_groups = 0x551;
    using Buffer = std::array<u8, FilePages::page_size>;
    Buffer* buffer{};
    FilePages* pool{};
    usize queued{};

    struct Packet
    {
        Packet* next{};
        u32 length{}, group{};
        std::array<u8, FilePages::page_size - 16> bytes{};
    };

    static constexpr u32 max_packets = 16;
    static constexpr u32 capacity = max_packets * FilePages::page_size;
    Packet *head{}, *tail{};
    u64 timeout_us{};
    u32 sndbuf{FilePages::page_size + 32}, rcvbuf{capacity};
    u32 packets{};
    bool overflow{};
    u8 events{};
    bool cap_ack{}, ext_ack{}, strict_check{};

    void publish()
    {
        __atomic_store_n(&events, static_cast<u8>((head ? 1 : 0) | (overflow ? 8 : 0)), __ATOMIC_RELEASE);
    }

    void consume()
    {
        auto* packet = head;
        head = head->next;
        if (!head)
        {
            tail = nullptr;
        }
        queued -= packet->length;
        --packets;
        publish();
        release_file_page(pool, packet);
    }

    void clear()
    {
        while (head)
        {
            consume();
        }
        release_file_page(pool, buffer);
        buffer = nullptr;
    }

    u8 ready() const
    {
        return __atomic_load_n(&events, __ATOMIC_ACQUIRE);
    }
};

constexpr u64 route_wait_key(u16 id)
{
    return 0x4e4c000000000000ULL | id;
}

struct OpenFileDescription
{
    bool used{false};
    u16 slot_id{invalid_description};
    u64 reservation{0}; // Unpublished canonical description, owned by one prepared operation.
    bool readable{false};
    bool writable{false};
    bool console{false};
    bool input_console{false};
    bool large_file{false};   // Size policy admitted when opening the description.
    bool child_events{false}; // Process-local poll of waitable exits.
    u16 process_job{};
    u32 pid_target{}; // Process IDs are never recycled.
    DescriptionFlags flags{};
    usize offset{0};
    u64 proc_inode{};

    // Position writers already serialize. Observing a second description
    // from fdinfo must never nest two position locks.
    void set_position(usize value)
    {
        __atomic_store_n(&offset, value, __ATOMIC_RELAXED);
    }

    usize references{0};
    usize unix_queue_references{0}; // Included in references, but never an external collection root.
    u16 pipe{invalid_description};
    // AF_UNIX stream endpoints receive from pipe and transmit to unix_write_pipe.
    u16 unix_write_pipe{invalid_description};
    bool unix_datagram{};
    u64 fifo_peer_generation{};
    UnixPeerCredentials pair_credentials{};
    UnixOptions unix_options{};
    u8 shutdown_mask{};
    private_pty::Handle pty_endpoint{}; // One canonical typed PTY endpoint; never console/pipe/UNIX backing.
    // The device node a path open converted (fstat reports it); none for raw
    // pairs and the boot stdio. Console I/O reads it only to exempt a
    // /dev/console open from job control (Linux redirected_tty_write).
    fs::TerminalNodeKind terminal_origin{};
    // A kernel control attribute this description opened; writes to a
    // cpu_online one go to the CPU hotplug service (docs/modules/sysfs.md).
    fs::ControlNode control{};
    UnixEndpointHandle unix_endpoint{}; // One pathname endpoint owner per canonical OFD.
    RouteDump route{};
    u32 native_udp_handle{0};                 // Zero is not a UDP socket; final OFD release retires the handle.
    net::TcpStreamHandle native_tcp_handle{}; // One stream owner per shared OFD.
    user::native::SharedFileHandle native_shared_file{}; // One volatile file owner per canonical OFD.
    DesktopHandle desktop{};        // An epoll instance or eventfd counter (desktop_objects.hpp); none otherwise.
    ModuleFileHandle module_file{}; // A module's file (module-files.md): its last release drops the file's reference.
    bool event_queue{};             // `module_file` is a file of /dev/events.
    fs::Node* node{nullptr};
    usize mount_id{0};
    fs::notify::Alias* alias{};
    FixedString<96> path{};
    using LongPath = std::array<char, path_capacity>;
    LongPath* long_path{};
    FilePages* path_pool{};

    [[nodiscard]] std::string_view open_path() const
    {
        return long_path ? std::string_view{long_path->data()} : path.view();
    }

    [[nodiscard]] bool process_local() const
    {
        return child_events || process_job || event_queue;
    }
};

// The file a flock names (Linux locks the inode): the node, the shared file,
// the pipe; any other description stands for itself.
inline u64 lock_file_key(u16 id, const OpenFileDescription& description)
{
    if (description.node)
    {
        return 0x1000000000000000ULL ^ static_cast<u64>(reinterpret_cast<uptr>(description.node));
    }
    if (description.native_shared_file)
    {
        return 0x2000000000000000ULL | (description.native_shared_file.generation << 16)
               | description.native_shared_file.slot;
    }
    // A UNIX socket can acquire transport pipes after a lock was taken.
    if (!description.unix_endpoint && description.unix_write_pipe == invalid_description
        && description.pipe != sched::invalid_description)
    {
        return 0x3000000000000000ULL | description.pipe;
    }
    return 0x4000000000000000ULL | id;
}

// Diagnostic counters saturate; they never grant or discharge a provider hold.
struct ResourceDrainReport
{
    Status first_failure{};
    usize operations{}, descriptors_consumed{}, cwd_consumed{}, failed_releases{};
    usize descriptions_remaining{}, reservations_remaining{};
    i32 first_failed_fd{-1};
    u16 first_failed_description{invalid_description};
    usize first_failed_mount_id{};
    bool first_failed_cwd{}, active{};
};

class FilesLock;

#if defined(OK_HOSTED_LOCK_MODEL)
struct LookupCounts
{
    usize slots{}, leaves{}, descriptions{};
};

inline thread_local LookupCounts lookup_counts;
#endif

class FileDescriptorTable final
{
    // Stdio and early boot operations precede native frame activation.
    static constexpr usize local = 8;
    static constexpr usize width = 128;
    static constexpr usize words = (max_process_fds + 31) / 32;
    static_assert(words <= 32);
    using Map = std::array<u32, words>;
    using Leaf = std::array<FileDescriptor, width>;

    struct Page
    {
        std::atomic<Leaf*> entries{};
        FilePages* pool{};
    };

    std::array<FileDescriptor, local> small_{};
    std::array<Page, (max_process_fds - local + width - 1) / width> pages_{};
    Map used_{}, reserved_{}, exec_{};
    u32 occupied_words_{}, exec_words_{}, full_words_{};
    usize count_{};

    static void set(u32& word, u32 bit, bool on)
    {
        if (on)
        {
            word |= bit;
        }
        else
        {
            word &= ~bit;
        }
    }

    template <class Bits>
    static i32 next(i32 start, i32 limit, u32 summary, Bits bits)
    {
        if (start < 0 || start >= limit || start >= static_cast<i32>(max_process_fds))
        {
            return -1;
        }
        auto candidates = summary & (~u32{0} << (start / 32));
        while (candidates)
        {
            const auto word = lowest_bit(candidates);
            if (word >= static_cast<i32>(words))
            {
                break;
            }
            auto mask = bits(word);
            if (word == start / 32)
            {
                mask &= ~u32{0} << (start % 32);
            }
            if (mask)
            {
                const i32 fd = word * 32 + lowest_bit(mask);
                return fd < limit && fd < static_cast<i32>(max_process_fds) ? fd : -1;
            }
            candidates &= candidates - 1;
        }
        return -1;
    }

public:
    using FdLike = i32;
    FileDescriptorTable() = default;
    FileDescriptorTable(const FileDescriptorTable&) = delete;
    FileDescriptorTable& operator=(const FileDescriptorTable&) = delete;

    FileDescriptorTable(FileDescriptorTable&& other) noexcept
    {
        *this = std::move(other);
    }

    FileDescriptorTable& operator=(FileDescriptorTable&& other) noexcept;

    ~FileDescriptorTable()
    {
        clear();
    }

    // Only after all users of the table have quiesced.
    void clear();
    Status ensure(i32 fd, FilePages* pool, FilesLock* lock = nullptr);
    Status open_slot(FdLike fd);
    Status close_slot(FdLike fd);
    Status clone_from(const FileDescriptorTable& source);
    [[nodiscard]] bool contains(FdLike fd) const;

    [[nodiscard]] usize open_count() const
    {
        return count_;
    }

    Status set_close_on_exec(FdLike fd, bool enabled)
    {
        const auto* slot = entry(fd);
        if (!slot || !slot->used)
        {
            return Status::bad_descriptor("bad file descriptor");
        }
        auto changed = *slot;
        changed.close_on_exec = enabled;
        assign(fd, changed);
        return {};
    }

    [[nodiscard]] const FileDescriptor* entry(i32 fd) const
    {
        return const_cast<FileDescriptorTable&>(*this).mutable_entry(fd);
    }

private:
    friend class SchedulerState;

    [[nodiscard]] FileDescriptor* mutable_entry(i32 fd)
    {
#if defined(OK_HOSTED_LOCK_MODEL)
        ++lookup_counts.slots;
#endif
        const auto n = static_cast<usize>(fd);
        if (n < local)
        {
            return &small_[n];
        }
        if (n >= max_process_fds)
        {
            return nullptr;
        }
#if defined(OK_HOSTED_LOCK_MODEL)
        ++lookup_counts.leaves;
#endif
        auto* page = pages_[(n - local) / width].entries.load(std::memory_order_acquire);
        return page ? &(*page)[(n - local) % width] : nullptr;
    }

    // Under files, or for a private snapshot. The slot and all maps change together.
    void assign(i32 fd, FileDescriptor value)
    {
        assign(fd, *mutable_entry(fd), value);
    }

    void assign(i32 fd, FileDescriptor& slot, FileDescriptor value)
    {
        const auto word = fd / 32;
        const auto bit = 1u << (fd % 32);
        count_ -= !!(used_[word] & bit);
        count_ += value.used;
        slot = value;
        set(used_[word], bit, value.used);
        set(reserved_[word], bit, value.reservation != 0);
        // Process-local watches close even after dup or F_SETFD clears the flag.
        set(exec_[word], bit, value.used && (value.close_on_exec || (value.open && value.open->process_local())));
        set(occupied_words_, 1u << word, used_[word] != 0);
        set(exec_words_, 1u << word, exec_[word] != 0);
        set(full_words_, 1u << word, (used_[word] | reserved_[word]) == ~u32{0});
    }

public:
    [[nodiscard]] i32 lowest_free(i32 start, i32 limit) const
    {
        return next(start, limit, ~full_words_, [&](usize word) { return ~(used_[word] | reserved_[word]); });
    }

    [[nodiscard]] i32 next_open(i32 start, bool exec = false) const
    {
        return next(
            start,
            max_process_fds,
            exec ? exec_words_ : occupied_words_,
            [&](usize word) { return exec ? exec_[word] : used_[word]; }
        );
    }

    [[nodiscard]] i32 missing_leaf(const FileDescriptorTable& source) const
    {
        for (auto fd = source.next_open(local); fd >= 0;)
        {
            if (entry(fd))
            {
                const auto next_page = (static_cast<usize>(fd) - local) / width + 1;
                fd = source.next_open(local + next_page * width);
                continue;
            }
            const auto* open = source.entry(fd)->open;
            if (!open || !open->process_local())
            {
                return fd;
            }
            fd = source.next_open(fd + 1);
        }
        return -1;
    }

    [[nodiscard]] bool has_reservations() const
    {
        for (auto word : reserved_)
        {
            if (word)
            {
                return true;
            }
        }
        return false;
    }

    template <class Visitor>
    void visit(Visitor&& visit) const
    {
        for (i32 fd = next_open(0); fd >= 0; fd = next_open(fd + 1))
        {
            visit(fd, *entry(fd));
        }
    }
};

// The areas ascend and do not overlap. They move, so that publishing a map
// that was built cannot fail; only clone_from() copies.
class MemoryMap final
{
    // An executed image fits without a page: its load segments, those of an
    // interpreter, the stack and the kernel's own pages.
    static constexpr usize local = 24;
    static_assert(local >= 2 * max_elf_load_segments + 4);

public:
    MemoryMap() = default;

    // The areas past the local ones take pages from `pool`.
    explicit MemoryMap(FilePages* pool)
        : pool_(pool)
    {
    }

    MemoryMap(MemoryMap&& other) noexcept
        : areas_(std::move(other.areas_))
        , count_(std::exchange(other.count_, 0))
        , pool_(other.pool_)
    {
    }

    MemoryMap& operator=(MemoryMap&& other) noexcept
    {
        if (this != &other)
        {
            areas_ = std::move(other.areas_);
            count_ = std::exchange(other.count_, 0);
            pool_ = other.pool_;
        }
        return *this;
    }

    Status add_area(memory::VmArea area);

    // A uniform native edit needs at most two surviving edges and one new
    // area. Preflight capacity before the backend changes any translation.
    template <typename Publish>
    Status edit_native(FilePages& pool, uptr begin, uptr end, usize permissions, Publish publish)
    {
        if (begin >= end)
        {
            return Status::invalid_argument("invalid memory map edit");
        }
        usize first = begin ? above(begin - 1) : 0;
        if (first && areas_[first - 1].base + areas_[first - 1].length >= begin)
        {
            --first;
        }
        const auto last = above(end);
        std::array<memory::VmArea, 3> edges;
        usize n = 0;
        auto add = [&](uptr base, uptr limit, usize access)
        {
            if (n && edges[n - 1].base + edges[n - 1].length == base && edges[n - 1].permissions == access)
            {
                edges[n - 1].length += limit - base;
            }
            else
            {
                edges[n++] = {base, limit - base, access};
            }
        };
        if (first < last && areas_[first].base < begin)
        {
            const auto& left = areas_[first];
            add(left.base, begin, left.permissions);
        }
        if (permissions)
        {
            add(begin, end, permissions);
        }
        if (first < last)
        {
            const auto& right = areas_[last - 1];
            if (right.base + right.length > end)
            {
                add(end, right.base + right.length, right.permissions);
            }
        }
        const usize total = count_ - (last - first) + n;
        if (count_ <= local)
        {
            pool_ = &pool;
        }
        if (!areas_.ensure(pool_, total))
        {
            areas_.trim(count_);
            return Status::no_memory("native VM area capacity exceeded");
        }
        if (auto status = publish(); !status)
        {
            areas_.trim(count_);
            return status;
        }
        if (total < count_)
        {
            for (usize i = last; i < count_; ++i)
            {
                areas_[i - (count_ - total)] = areas_[i];
            }
        }
        else if (total > count_)
        {
            for (usize i = count_; i > last; --i)
            {
                areas_[i - 1 + (total - count_)] = areas_[i - 1];
            }
        }
        for (usize i = 0; i < n; ++i)
        {
            areas_[first + i] = edges[i];
        }
        count_ = total;
        areas_.trim(count_);
        return {};
    }

    [[nodiscard]] usize first_ending_after(uptr address) const
    {
        const auto index = above(address);
        return index && areas_[index - 1].contains(address) ? index - 1 : index;
    }

    void merge_neighbours();
    Status clone_from(const MemoryMap& source);
    Status replace_with(memory::VmArea area);
    [[nodiscard]] usize unbacked_bytes(uptr begin = 0, uptr end = ~uptr{0}) const;
    [[nodiscard]] bool contains(uptr address, usize length) const;
    [[nodiscard]] bool allows_user_access(uptr address, usize length, usize permissions) const;
    [[nodiscard]] Status require_user_access(uptr address, usize length, usize permissions) const;

    [[nodiscard]] usize area_count() const
    {
        return count_;
    }

    [[nodiscard]] const memory::VmArea* area(usize index) const;

private:
    // The first area that begins above `address`.
    [[nodiscard]] usize above(uptr address) const;
    [[nodiscard]] const memory::VmArea* containing(uptr address, usize length) const;
    [[nodiscard]] const memory::VmArea* ending_at(uptr address) const;

    FileBuffer<memory::VmArea, max_memory_areas, local> areas_{};
    usize count_{};
    FilePages* pool_{};
};

struct MemoryMapping
{
    bool used{false};
    uptr address{0};
    usize length{0};
    u32 protection{0};
    u32 flags{0};
    i32 fd{-1};
    usize offset{0};
};

enum class UserPersonality : u8
{
    native,
    linux
};

// One RLIMIT value pair, laid out like the UAPI `ok_rlimit`; ~0 is unlimited.
struct ResourceLimit
{
    u64 current{~u64{0}};
    u64 maximum{~u64{0}};
};

inline constexpr u64 default_stack_limit = 8 * 1024 * 1024;

// The limits a process has of its own and the kernel enforces: RLIMIT_AS,
// RLIMIT_NPROC, RLIMIT_DATA, RLIMIT_STACK and RLIMIT_NOFILE. Mappings are eager, so every
// mapped user page is the process's charge against the address space limit;
// the data limit bounds the brk heap, the stack limit the growth of the
// initial stack, and the open files limit the descriptor numbers handed out.
// Inherited by fork, kept by exec. A change runs under the kernel lock and
// holds mm (memory) or files_lock (open files); a reader holds one of them.
struct ResourceLimits
{
    ResourceLimit tasks{};
    ResourceLimit address_space{};
    ResourceLimit data{};
    ResourceLimit stack{default_stack_limit, ~u64{0}};
    ResourceLimit open_files{max_process_fds, max_process_fds};
    // Retain Linux policy values even for resources without an accounting hook.
    std::array<ResourceLimit, 16> other = []()
    {
        std::array<ResourceLimit, 16> values{};
        values.fill(ResourceLimit{});
        values[4] = {0, ~u64{0}};
        values[mqueue::resource] = {mqueue::user_bytes, mqueue::user_bytes};
        values[13] = values[14] = {0, 0};
        return values;
    }();

    // Common UAPI resource numbers (x86_64 Linux): RLIMIT_DATA 2,
    // RLIMIT_STACK 3, RLIMIT_NPROC 6, RLIMIT_NOFILE 7, RLIMIT_AS 9.
    [[nodiscard]] ResourceLimit* find(uptr resource)
    {
        switch (resource)
        {
            case 2:
                return &data;
            case 3:
                return &stack;
            case 6:
                return &tasks;
            case 7:
                return &open_files;
            case 9:
                return &address_space;
            default:
                return nullptr;
        }
    }

    [[nodiscard]] ResourceLimit& linux_limit(usize index)
    {
        auto* enforced = find(index);
        return enforced ? *enforced : other[index];
    }

    [[nodiscard]] Status admit(usize pages, usize page_size) const
    {
        return pages > address_space.current / page_size ? Status::no_memory("process address-space quota exceeded")
                                                         : Status::success();
    }

    // Descriptor numbers below this may be handed out.
    [[nodiscard]] i32 descriptors() const
    {
        return static_cast<i32>(open_files.current < max_process_fds ? open_files.current : max_process_fds);
    }

    // Errno-style result. Lowering below current usage is allowed (growth then
    // fails); only a privileged caller may raise a maximum, and nobody the open
    // files past what the descriptor table holds. The caller holds the lock.
    i64 update(ResourceLimit& limit, ResourceLimit requested, bool privileged)
    {
        if (requested.current > requested.maximum)
        {
            return -22;
        }
        if ((requested.maximum > limit.maximum && !privileged)
            || (&limit == &open_files && requested.maximum > max_process_fds))
        {
            return -1;
        }
        limit = requested;
        return 0;
    }
};

// One process's address-space gate (rank mm, class B: its holder may wait
// for quiesce_root, a frame copy or a lower gate). It covers the VM records
// (native_pages, memory, mappings), native_space publication, the program
// break, limits, space_sequence and dead. Translation writers
// (remap, destroy_space) of a live space run holding it.
//
// native_space is published under a seqcount: space_sequence is odd while
// the holder rewrites the handle, so a reader without the gate (a user entry)
// retries a torn copy. translation_sequence moves after the holder changed a
// translation of the live space in place (copy-on-write resolution); a page
// fault taken while the change ran finds it moved once it holds the gate.
// `dead` is set once teardown retired the space; a later holder finds
// nothing to change.
//
// A process record is copied when the table compacts (reap), never while its
// gate is held: a copy takes the sequence and `dead`, and a fresh gate.
class AddressSpaceGate final
{
public:
    constexpr AddressSpaceGate() noexcept = default;

    AddressSpaceGate(const AddressSpaceGate& other) noexcept
        : space_sequence(other.space_sequence.load(std::memory_order_relaxed))
        , translation_sequence(other.translation_sequence.load(std::memory_order_relaxed))
        , dead(other.dead)
    {
    }

    AddressSpaceGate& operator=(const AddressSpaceGate& other) noexcept
    {
        if (this != &other)
        {
            space_sequence.store(other.space_sequence.load(std::memory_order_relaxed), std::memory_order_relaxed);
            translation_sequence.store(
                other.translation_sequence.load(std::memory_order_relaxed),
                std::memory_order_relaxed
            );
            dead = other.dead;
        }
        return *this;
    }

    [[nodiscard]] Status enter() noexcept
    {
        return gate_.enter();
    }

    void leave() noexcept
    {
        gate_.leave();
    }

    [[nodiscard]] bool try_enter() noexcept
    {
        return gate_.try_enter();
    }

    [[nodiscard]] bool owned_by_current_cpu() const noexcept
    {
        return gate_.owned_by_current_cpu();
    }

    [[nodiscard]] bool held() const noexcept
    {
        return gate_.held();
    }

    // Holds the gate for a scope unless this CPU holds it already (a nested
    // user-access resolution inside a held stretch).
    class Hold final
    {
    public:
        explicit Hold(AddressSpaceGate& gate) noexcept
            : gate_(gate)
            , entered_(gate.gate_.enter_scope())
        {
        }

        ~Hold()
        {
            if (entered_)
            {
                gate_.leave();
            }
        }

        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;

    private:
        AddressSpaceGate& gate_;
        bool entered_;
    };

    // After the in-place change is complete (its translations installed);
    // only the holder writes, with a load and a store.
    void translations_changed() noexcept
    {
        translation_sequence.store(translation_sequence.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    std::atomic<u32> space_sequence{};
    std::atomic<u32> translation_sequence{};
    bool dead{};

private:
    smp::ServingGate<smp::LockRank::mm> gate_{};
};

// One process's `files` lock (class A, rank files): the descriptor table
// (slots, reservations), cwd_node/cwd_mount_id and file_mode_mask. Held
// for memory work only. A sole caller can borrow a stable slot during an
// immediate poll. Provider calls, description releases and user copies
// happen after the lock is dropped. A
// spin lock on every profile, like the task locks (task_table.hpp), because
// process records sit in the exported layout. Copying a ProcessResources
// (fork, the record's initialization) gives the copy a fresh, free lock.
class FilesLock final
{
public:
    using Lock = smp::RankedSpinLock<smp::LockRank::files>;
    constexpr FilesLock() noexcept = default;

    FilesLock(const FilesLock&) noexcept
    {
    }

    FilesLock& operator=(const FilesLock&) noexcept
    {
        return *this;
    }

    [[nodiscard]] Lock& lock() noexcept
    {
        return lock_;
    }

    [[nodiscard]] bool owned_by_current_cpu() const noexcept
    {
        return lock_.owned_by_current_cpu();
    }

private:
    Lock lock_{};
};

struct ExecVectors
{
    uptr environment{};
    usize environment_bytes{}, auxiliary_bytes{};
#if defined(__i386__)
    std::array<u8, 32 * sizeof(uptr)> auxiliary{};
#else
    std::array<u8, 30 * sizeof(uptr)> auxiliary{};
#endif
};

struct ProcessResources
{
    memory::OomPolicy oom{};
    u64 age_round{};
    usize age_cursor{};
    bool age_revisit{};
    enum class LockFuture : u8
    {
        none,
        populate,
        on_fault
    };
    LockFuture lock_future{}; // Under mm. Neither fork nor exec inherits it.
    uptr unfunded{};
    usize unix_receive_operations{};        // Prepared UNIX receives/accepts prevent resource retirement.
    usize prepared_descriptor_operations{}; // PID-resolved TCP admission shares descriptor tokens with UNIX receive.
    UserPersonality personality{UserPersonality::native};
    // The native SHM gate serializes membership and shrink rollback.
    ProcessResources* shm_next{};
    ProcessResources** shm_previous{};
    void* shm_rollback{};
    arch::execution::AddressSpace native_space{};
    user::native::MappingPages native_pages{};
    FileDescriptorTable files{};
    MemoryMap memory{};
    std::array<MemoryMapping, 32> mappings{};
    fs::Node* cwd_node{nullptr};
    FixedString<path_capacity> cwd_path{};
    usize cwd_mount_id{0};
    uptr program_break_base{0x1000'0000};
    uptr program_break{0x1000'0000};
    uptr program_break_limit{0x1010'0000};
    // The main thread's stack, [stack_begin, stack_end): it grows down on
    // demand (docs/modules/process-resources.md). Guarded by mm.
    uptr stack_begin{}, stack_end{};
    ExecVectors vectors{};
    uptr next_mapping_address{0x2000'0000};
    u32 file_mode_mask{0022};
    bool event_queues_disabled{}; // EQ_DISABLE: for good, and for every child. Relaxed atomic access.
    ResourceLimits limits{};
    bool nproc_exceeded{};
    AddressSpaceGate mm{};
    bool replacing_image{}; // Under mm, from scheduler commit through command publication.
    mutable FilesLock files_lock{};

    // The scheduler keeps the lender frozen until exec or exit.
    ProcessResources* vfork_memory{};
    u64 vfork_claimer{};

    [[nodiscard]] ProcessResources& vm() noexcept
    {
        return vfork_memory ? *vfork_memory : *this;
    }

    [[nodiscard]] const ProcessResources& vm() const noexcept
    {
        return vfork_memory ? *vfork_memory : *this;
    }

    // The operation already pins the description. Check the installation as one unit.
    [[nodiscard]] bool installed(i32 fd, u16 description, u64 token) const
    {
        const FilesLock::Lock::Guard guard(files_lock.lock());
        const auto* slot = files.entry(fd);
        return slot && slot->used && slot->description == description && slot->installation == token;
    }
};

// The effective change of one of the process's own limits under the lock its
// readers hold; the kernel lock orders the callers.
[[nodiscard]] inline i64 change_limit(
    ProcessResources& resources,
    ResourceLimit& limit,
    ResourceLimit requested,
    bool privileged
)
{
    if (&limit == &resources.limits.open_files)
    {
        const FilesLock::Lock::Guard files(resources.files_lock.lock());
        return resources.limits.update(limit, requested, privileged);
    }
    const AddressSpaceGate::Hold hold(resources.mm);
    return resources.limits.update(limit, requested, privileged);
}

// The mm holder publishes a new handle (seqcount writer).
inline void publish_native_space(ProcessResources& resources, const arch::execution::AddressSpace& space) noexcept
{
    smp::check_held(resources.mm, "publish_native_space");
    resources.unfunded = 0;
    resources.age_cursor = 0;
    resources.age_revisit = false;
    auto& sequence = resources.mm.space_sequence;
    const auto start = sequence.load(std::memory_order_relaxed);
    sequence.store(start + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    std::atomic_ref<uptr>{resources.native_space.root}.store(space.root, std::memory_order_relaxed);
    std::atomic_ref<u32>{resources.native_space.slot}.store(space.slot, std::memory_order_relaxed);
    std::atomic_ref<u32>{resources.native_space.generation}.store(space.generation, std::memory_order_relaxed);
    sequence.store(start + 2, std::memory_order_release);
}

// A consistent copy of the handle without the gate (seqcount reader).
[[nodiscard]] inline arch::execution::AddressSpace read_native_space(const ProcessResources& resources) noexcept
{
    auto& space = const_cast<arch::execution::AddressSpace&>(resources.native_space);
    for (;;)
    {
        const auto before = resources.mm.space_sequence.load(std::memory_order_acquire);
        const arch::execution::AddressSpace copy{
            std::atomic_ref<uptr>{space.root}.load(std::memory_order_relaxed),
            std::atomic_ref<u32>{space.slot}.load(std::memory_order_relaxed),
            std::atomic_ref<u32>{space.generation}.load(std::memory_order_relaxed)
        };
        std::atomic_thread_fence(std::memory_order_acquire);
        if ((before & 1) == 0 && resources.mm.space_sequence.load(std::memory_order_relaxed) == before)
        {
            return copy;
        }
        arch::ArchOperations::spin_pause();
    }
}

inline constexpr usize max_process_pipes = 512;
// The last slots of each table are claimed only by system accounts
// (user::is_system_uid), so that an ordinary user's programs cannot keep the
// greeter, sessiond or PID1 from connecting: sixteen connections' worth.
inline constexpr usize system_open_descriptions = 64;
inline constexpr usize system_unix_endpoints = 32;
inline constexpr usize system_process_pipes = 32;
static_assert(system_unix_endpoints == system_process_pipes && system_open_descriptions >= system_unix_endpoints);
// PIPE_BUF also bounds the per-call staging area and UNIX rings.
inline constexpr usize pipe_capacity = 4096;
inline constexpr usize max_pipe_capacity = 16 * pipe_capacity;
inline constexpr usize pipe_extra_budget = 32 * (max_pipe_capacity - pipe_capacity);
inline constexpr usize max_unix_rights = 8;
inline constexpr usize max_unix_records = 8;

struct UnixRightsRecord
{
    bool used{};
    usize start{}, end{}, count{};
    std::array<u16, max_unix_rights> descriptions{};
};

// A pipe or AF_UNIX stream buffer. Ring, counts, revision and rights records
// are changed under the scheduler's per-pipe `pipe` lock (rank pipe).
// `readers`/`writers` count the referenced open descriptions that read from
// or write into it (a description counts from its first reference to its
// last release), replacing a scan of every description.
struct PipeBuffer
{
    bool used{false};
    u16 readers{0};
    u16 writers{0};
    u16 closing{}; // Keep the channel reserved until all endpoint wakes finish.
    bool shut{};
    bool splice_read{};
    fs::Node* fifo{};
    u64 reader_generation{1}, writer_generation{1};
    bool datagram{};
    usize packet_head{};

    struct Writer
    {
        UnixPeerCredentials identity{};
        usize end{};
    };

    std::array<Writer, 16> writers_by_range{};
    usize ranges{};

    [[nodiscard]] usize available() const
    {
        return ranges == writers_by_range.size() ? 0 : capacity - size;
    }

    bool mark_writer(UnixPeerCredentials identity, usize count)
    {
        if (!count || !identity.pid)
        {
            return true;
        }
        if (!ranges || writers_by_range[ranges - 1].identity != identity)
        {
            if (ranges == writers_by_range.size())
            {
                return false;
            }
            ++ranges;
        }
        writers_by_range[ranges - 1] = {identity, size + count};
        return true;
    }

    void consume_writers(usize bytes)
    {
        usize kept{};
        for (usize i = 0; i < ranges; ++i)
        {
            const auto& writer = writers_by_range[i];
            if (writer.end > bytes)
            {
                writers_by_range[kept++] = {writer.identity, writer.end - bytes};
            }
        }
        ranges = kept;
    }

    u16 rights_count{0}; // Used rights records.
    u64 revision{1};
    usize head{0};
    usize size{0};
    usize capacity{pipe_capacity};
    u64 inode{};
    u32 uid{}, gid{};
    bool paged{};
    u8 extra_pages{};
    std::array<uptr, max_pipe_capacity / pipe_capacity - 1> pages{};
    // The first page. It belongs to the slot (SchedulerState::pipe_rings_).
    std::byte* data{};

    // The address modulus stays fixed across F_SETPIPE_SZ.
    [[nodiscard]] usize position(usize offset) const
    {
        return (head + offset) % (paged ? max_pipe_capacity : pipe_capacity);
    }

    std::byte& byte(usize offset)
    {
        const auto index = position(offset);
        if (index < pipe_capacity)
        {
            return data[index];
        }
        return reinterpret_cast<std::byte*>(pages[index / pipe_capacity - 1])[index % pipe_capacity];
    }

    // Growth changes capacity, never the position modulus or a page's address.
    template <class Byte>
    void transfer(usize offset, std::span<Byte> bytes)
    {
        while (!bytes.empty())
        {
            const usize room = pipe_capacity - position(offset) % pipe_capacity;
            const usize length = bytes.size() < room ? bytes.size() : room;
            if constexpr (std::is_const_v<Byte>)
            {
                bulk::copy(&byte(offset), bytes.data(), length);
            }
            else
            {
                bulk::copy(bytes.data(), &byte(offset), length);
            }
            offset += length;
            bytes = bytes.subspan(length);
        }
    }

    std::array<UnixRightsRecord, max_unix_records> rights{};
};
enum class ThreadWaitReason : u8
{
    none,
    child,
    pipe_read,
    pipe_write,
    deadline,
    console_read,
    poll,
    futex,
    signal_suspend = 8,
    signal_wait = 9,
    vfs_operation = 10,
    udp_receive = 11,
    tcp_stream = 12,
    pty_read = 13,
    pty_write = 14,
    // A terminal call parked by job control, keyed by terminal (0 console,
    // 1 + PTY slot); it re-dispatches when the wait completes.
    job_control = 15,
    // A write to /sys/devices/system/cpu/cpuN/online waiting for CPU 0's
    // hotplug service; uninterruptible, keyed 0 (docs/modules/sysfs.md).
    cpu_hotplug = 16,
    // A blocking read on a display or input descriptor, linked on the
    // channel keyed by its node (docs/modules/display-input.md); it
    // re-dispatches when the wait completes.
    device_read = 17,
    job_empty = 18
};

struct ThreadLocalState
{
    uptr fs_base{0};
    uptr gs_base{0};
    uptr clear_tid_address{0};
    uptr set_tid_address{0};
    uptr robust_list{0};
    usize robust_list_length{0};
};

} // namespace ok::sched
