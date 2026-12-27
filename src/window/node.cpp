// /dev/windows (docs/modules/window-service.md): the window service's requests,
// events and buffer mappings for user programs, and the memory of its records.
// It is a module file of the kernel itself (docs/modules/module-files.md), so
// both personalities, poll, fork, descriptor passing and process exit work as
// they do for a driver's node.
//
// `lock` (rank window) guards the service. No memory is allocated, cleared or
// freed, no user memory copied and nobody woken while it is held.

#include "ok/window/node.hpp"

#include "ok/arch/clock.hpp"
#include "ok/core/module_files.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/display/seat.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/rcu_state.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/module_mappings.hpp"
#include "ok/window/input.hpp"
#include "ok/window/service.hpp"

#include <new>
#include <type_traits>
#include <utility>

namespace ok::window
{
namespace
{
using Lock = smp::FineLock<smp::LockRank::window>;
using Guard = Lock::Guard;

constinit Lock lock{};
constinit Service service{};

// A fork shares its view.
struct PictureView
{
    Buffer* buffer{};
    usize references{};
};

// Reserved for the node's lifetime. Revocation must work without allocating.
memory::PhysicalFrame zero_page{};
// The file that mapped the last view, only compared; its mappings hold it.
const ModuleFile* viewer{};
bool revoking{};
constinit std::array<InputDecoder, OK_INPUT_MAX_DEVICES> decoders{};

constexpr usize read_chunk = 16;
static_assert(ordinary_connections == fs::ModuleFileTable::ordinary_window_files);
static_assert(
    ordinary_connections + 2 * (1 + OK_WINDOW_MAX_DESKTOPS + OK_WINDOW_MAX_DESKTOPS - 1)
    == fs::ModuleFileTable::kernel_file_capacity
);

i64 result(const Status& status)
{
    if (status.code() == StatusCode::unsupported)
    {
        return -OK_EOPNOTSUPP;
    }
    return status ? 0 : -static_cast<i64>(syscall::ErrnoMapper::errno_for(status));
}

memory::ModuleMemory& kernel_memory()
{
    return native_module_loader().module_memory();
}

template <typename T>
T* make()
{
    auto object = kernel_memory().allocate(memory::kernel_memory_slot, sizeof(T), memory::AllocationContext::kernel);
    return object ? new (object.value()) T{} : nullptr;
}

template <typename T>
void discard(T* object)
{
    static_cast<void>(kernel_memory().free(memory::kernel_memory_slot, object, sizeof(T)));
}

uptr make_page()
{
    auto page = kernel_memory().allocate_pages(memory::kernel_memory_slot, 0, memory::AllocationContext::kernel);
    return page ? page.value().address : 0;
}

void discard_page(uptr address)
{
    if (auto page = kernel_memory().page_of(address))
    {
        static_cast<void>(kernel_memory().put_pages(page.value()));
    }
}

usize storage_bytes(const Buffer& buffer)
{
    return buffer_tables(buffer.pages) * sizeof(uptr);
}

uptr& page_entry(const Buffer& buffer, usize page)
{
    const uptr table = static_cast<uptr*>(buffer.storage)[page / table_entries];
    return reinterpret_cast<uptr*>(table)[page % table_entries];
}

void discard_buffer(Buffer* buffer)
{
    if (buffer->storage)
    {
        // Tables are filled in order: the first empty entry ends them.
        auto* const tables = static_cast<uptr*>(buffer->storage);
        for (usize page = 0; page < buffer->pages && tables[page / table_entries]; ++page)
        {
            const uptr address = page_entry(*buffer, page);
            if (!address)
            {
                break;
            }
            discard_page(address);
            smp::rcu_checkpoint();
        }
        for (usize table = 0; table < storage_bytes(*buffer) / sizeof(uptr) && tables[table]; ++table)
        {
            discard_page(tables[table]);
        }
        static_cast<void>(kernel_memory().free(memory::kernel_memory_slot, buffer->storage, storage_bytes(*buffer)));
    }
    discard(buffer);
}

// The pages arrive cleared, so a program never sees another's picture.
bool fill_buffer(Buffer& buffer)
{
    auto storage =
        kernel_memory().allocate(memory::kernel_memory_slot, storage_bytes(buffer), memory::AllocationContext::kernel);
    if (!storage)
    {
        return false;
    }
    buffer.storage = storage.value();
    for (usize page = 0; page < buffer.pages; ++page)
    {
        smp::rcu_checkpoint();
        auto& table = static_cast<uptr*>(buffer.storage)[page / table_entries];
        if (!table && !(table = make_page()))
        {
            return false;
        }
        if (!(page_entry(buffer, page) = make_page()))
        {
            return false;
        }
    }
    return true;
}

void discard(Retired& retired)
{
    if (retired.index)
    {
        discard(retired.index);
    }
    while (auto* account = retired.accounts)
    {
        retired.accounts = account->next;
        discard(account);
    }
    while (auto* window = retired.windows)
    {
        retired.windows = window->next;
        discard(window);
    }
    while (auto* buffer = retired.buffers)
    {
        retired.buffers = buffer->next;
        discard_buffer(buffer);
    }
    if (retired.pages)
    {
        const Guard guard(lock);
        service.refund_pages(retired);
    }
}

void discard(SceneWindows& snapshot)
{
    for (auto* page : snapshot.pages)
    {
        if (page)
        {
            discard(page);
        }
    }
}

// Pin one batch so new notifications cannot prolong this call.
void wake()
{
    std::array<ModuleFile*, fs::ModuleFileTable::kernel_file_capacity> files;
    usize count = 0;
    {
        const Guard guard(lock);
        service.take_wakes(
            [&](Connection& connection)
            {
                auto* file = static_cast<ModuleFile*>(connection.file);
                if (fs::kernel_module_files.reference(file))
                {
                    files[count++] = file;
                }
            }
        );
    }
    for (usize i = 0; i < count; ++i)
    {
        native_module_file_wake(files[i]);
        static_cast<void>(fs::kernel_module_files.put(files[i]));
    }
}

// Runs `request` under the lock, then frees what it retired and wakes.
template <typename Request>
Status run(Request&& request)
{
    Retired retired{};
    const Status status = [&]
    {
        const Guard guard(lock);
        return request(retired);
    }();
    discard(retired);
    wake();
    return status;
}

template <typename Record>
constexpr bool known_size(u32 size)
{
    if (size >= sizeof(Record))
    {
        return size <= OK_WINDOW_MAX_RECORD;
    }
    if constexpr (std::is_same_v<Record, ok_window_desktops>)
    {
        return size >= 8 && (size - 8) % sizeof(ok_window_desktop_info) == 0;
    }
    return (std::is_same_v<Record, ok_window_connect> && size == 16)
           || (std::is_same_v<Record, ok_window_create> && (size == 32 || size == 40))
           || (std::is_same_v<Record, ok_window_screen> && size == 28)
           || (std::is_same_v<Record, ok_window_frame> && size == 12)
           || (std::is_same_v<Record, ok_window_output> && (size == 20 || size == 36))
           || (std::is_same_v<Record, ok_window_budget> && (size == 8 || size == 12 || size == 16))
           || (std::is_same_v<Record, ok_window_toplevel> && (size == 24 || size == 280));
}

template <typename Record>
Status load(const ModuleCall& call, uptr address, Record& record)
{
    u32 size{};
    if (auto status = native_module_copy_from_user(call, &size, address, sizeof(size)); !status)
    {
        return status;
    }
    if (!known_size<Record>(size) || address > ~uptr{0} - (size - 1))
    {
        return Status::invalid_argument("record size");
    }
    const usize bytes = size < sizeof(record) ? size : sizeof(record);
    if (auto status = native_module_copy_from_user(call, &record, address, bytes); !status)
    {
        return status;
    }
    if (record.size != size)
    {
        return Status::invalid_argument("record size changed");
    }
    for (usize at = bytes; at < size;)
    {
        u8 tail[64];
        const usize count = size - at < sizeof(tail) ? size - at : sizeof(tail);
        if (auto status = native_module_copy_from_user(call, tail, address + at, count); !status)
        {
            return status;
        }
        for (usize i = 0; i < count; ++i)
        {
            if (tail[i])
            {
                return Status::invalid_argument("unknown window fields");
            }
        }
        at += count;
    }
    return Status::success();
}

template <typename Record>
Status store(const ModuleCall& call, uptr address, const Record& record)
{
    return native_module_copy_to_user(
        call,
        address,
        &record,
        record.size < sizeof(record) ? record.size : sizeof(record)
    );
}

Status create_desktop(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_desktop record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    static_assert(sizeof(WindowIndex) <= buffer_page_size);
    auto* index = make<WindowIndex>();
    if (!index)
    {
        return Status::no_memory("desktop index");
    }
    if (auto status = run([&](Retired&) { return service.reserve_desktop(connection, record); }); !status)
    {
        discard(index);
        return status;
    }
    const auto stored = store(call, argument, record);
    const auto finished =
        run([&](Retired&) { return service.finish_desktop(connection, record.desktop, *index, stored.ok()); });
    if (!finished)
    {
        discard(index);
    }
    return stored ? finished : stored;
}

Status create_window(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_create record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    auto* window = make<Window>();
    if (!window)
    {
        return Status::no_memory("window record");
    }
    if (auto status = run([&](Retired&) { return service.reserve_window(connection, record, *window); }); !status)
    {
        discard(window);
        return status;
    }
    const auto stored = store(call, argument, record);
    const auto finished =
        run([&](Retired&) { return service.finish_window(connection, record, *window, stored.ok()); });
    if (!finished)
    {
        discard(window);
    }
    return stored ? finished : stored;
}

Status create_buffer(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_buffer record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    auto* buffer = make<Buffer>();
    if (!buffer)
    {
        return Status::no_memory("buffer record");
    }
    if (auto status = run([&](Retired&) { return service.reserve_buffer(connection, record, *buffer); }); !status)
    {
        discard(buffer);
        return status;
    }
    const bool filled = fill_buffer(*buffer);
    const auto attached = run(
        [&](Retired& retired)
        {
            const auto status =
                filled ? service.attach_buffer(connection, record, *buffer) : Status::no_memory("buffer pages");
            if (!status)
            {
                service.cancel_buffer(*buffer, retired);
            }
            return status;
        }
    );
    if (!attached)
    {
        return attached;
    }
    const auto stored = store(call, argument, record);
    const auto finished =
        run([&](Retired& retired) { return service.finish_buffer(connection, *buffer, stored.ok(), retired); });
    return stored ? finished : stored;
}

// Between a clipboard item's pages and the program; copy(kernel bytes, user address, size).
template <typename Copy>
Status copy_item(const Buffer& item, uptr address, usize bytes, Copy&& copy)
{
    for (usize at = 0; at < bytes; at += buffer_page_size)
    {
        const usize size = bytes - at < buffer_page_size ? bytes - at : buffer_page_size;
        if (auto status = copy(reinterpret_cast<void*>(page_entry(item, at / buffer_page_size)), address + at, size);
            !status)
        {
            return status;
        }
    }
    return Status::success();
}

// The record's address and size name memory the program may use so.
bool names_memory(const ModuleCall& call, const ok_window_clipboard& record, usize bytes, bool write)
{
    return record.data == static_cast<uptr>(record.data)
           && (!bytes || native_module_user_range(call, static_cast<uptr>(record.data), bytes, write));
}

Status set_clipboard(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_clipboard record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    if (!native_module_user_range(call, argument, sizeof(record), true))
    {
        return Status::fault("clipboard answer");
    }
    Buffer* item{};
    if (record.length)
    {
        item = make<Buffer>();
        if (!item)
        {
            return Status::no_memory("clipboard record");
        }
        if (auto status = run([&](Retired&) { return service.reserve_clipboard(connection, record, *item); }); !status)
        {
            discard(item);
            return status;
        }
    }
    auto status = Status::success();
    if (!names_memory(call, record, record.length, false))
    {
        status = Status::fault("clipboard bytes");
    }
    else if (item && !fill_buffer(*item))
    {
        status = Status::no_memory("clipboard pages");
    }
    else if (item)
    {
        status = copy_item(
            *item,
            static_cast<uptr>(record.data),
            record.length,
            [&](void* bytes, uptr address, usize size)
            { return native_module_copy_from_user(call, bytes, address, size); }
        );
    }
    auto answer = record;
    if (status)
    {
        status = run([&](Retired&) { return service.prepare_clipboard(connection, answer, item); });
    }
    if (status)
    {
        status = store(call, argument, answer);
    }
    return run(
        [&](Retired& retired)
        {
            const auto set = status ? service.set_clipboard(connection, record, item, retired, answer.item) : status;
            if (!set && item)
            {
                service.cancel_buffer(*item, retired);
            }
            return set;
        }
    );
}

Status get_clipboard(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_clipboard record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    const usize room = record.length;
    Buffer* item{};
    auto status = run(
        [&](Retired&)
        {
            auto read = service.read_clipboard(connection, record);
            if (read)
            {
                item = read.value();
            }
            return read.status();
        }
    );
    if (!status)
    {
        return status;
    }
    const usize bytes = record.length < room ? record.length : room;
    status = !item ? Status::success()
             : names_memory(call, record, bytes, true)
                 ? copy_item(
                       *item,
                       static_cast<uptr>(record.data),
                       bytes,
                       [&](const void* from, uptr address, usize size)
                       { return native_module_copy_to_user(call, address, from, size); }
                   )
                 : Status::fault("clipboard bytes");
    if (status)
    {
        status = store(call, argument, record);
    }
    return run(
        [&](Retired& retired)
        {
            if (status)
            {
                service.obtained_clipboard(connection, record.item);
            }
            if (item)
            {
                service.unmap_buffer(*item, retired);
            }
            return status;
        }
    );
}

Status get_scene(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_scene record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    const usize room =
        record.capacity < OK_WINDOW_MAX_DESKTOP_WINDOWS ? record.capacity : OK_WINDOW_MAX_DESKTOP_WINDOWS;
    const usize bytes = room * sizeof(ok_window_scene_window);
    const auto address = static_cast<uptr>(record.windows);
    // Checked first: what changed since the scene before is told once.
    if (!native_module_user_range(call, argument, sizeof(record), true) || record.windows != address
        || (bytes && !native_module_user_range(call, address, bytes, true)))
    {
        return Status::fault("the scene's room");
    }
    SceneWindows snapshot{};
    {
        const Guard guard(lock);
        if (auto status = service.check_compositor(connection); !status)
        {
            return status;
        }
        if (revoking)
        {
            return Status::no_device("seat lost");
        }
        snapshot = std::exchange(connection.snapshot, {});
    }
    // Concurrent calls each own their copy until the last user store.
    auto status = Status::success();
    for (usize i = 0; i * SceneWindows::per_page < room; ++i)
    {
        auto& page = snapshot.pages[i];
        if (!page && !(page = make<SceneWindows::Page>()))
        {
            status = Status::no_memory("scene page");
            break;
        }
    }
    u64 generation{};
    if (status)
    {
        const Guard guard(lock);
        status =
            revoking ? Status::no_device("seat lost") : service.take_scene(connection, record, snapshot, generation);
    }
    const bool taken = status.ok();
    for (usize at = 0; status && at < record.count; at += SceneWindows::per_page)
    {
        const usize left = record.count - at;
        const usize count = left < SceneWindows::per_page ? left : SceneWindows::per_page;
        constexpr usize stride = sizeof(ok_window_scene_window);
        status = native_module_copy_to_user(call, address + at * stride, &snapshot[at], count * stride);
    }
    if (status)
    {
        status = store(call, argument, record);
    }
    {
        const Guard guard(lock);
        // During revocation the zap must finish before the scene lets go.
        if (taken && !revoking)
        {
            service.finish_scene(connection, record.serial, generation, status.ok());
        }
        for (usize i = 0; i < snapshot.pages.size(); ++i)
        {
            if (!connection.snapshot.pages[i])
            {
                connection.snapshot.pages[i] = std::exchange(snapshot.pages[i], nullptr);
            }
        }
    }
    discard(snapshot);
    wake();
    return status;
}

// A transition takes this lock before it changes the recipient. Both
// interception and a later offer run entirely inside that same lock.
sched::PtyField::Wake revoke_pty(u64 generation)
{
    const Guard guard(lock);
    service.revoke_pty(generation);
    return wake;
}

template <typename Operation>
Status with_master(Connection& connection, const ModuleCall& call, i32 fd, Operation&& operation)
{
    auto* scheduler = module_file_binding.scheduler;
    const auto* caller = scheduler ? scheduler->own_slot(call.pid) : nullptr;
    if (!caller)
    {
        return Status::permission("no calling terminal process");
    }
    auto master = scheduler->pin_descriptor(caller->process->resources(), fd, true);
    if (!master)
    {
        return Status::bad_descriptor("missing PTY descriptor");
    }
    if (!master->pty_endpoint || master->pty_endpoint.side != sched::private_pty::Side::master)
    {
        return Status::not_terminal("field needs a PTY master");
    }
    if (!master->writable)
    {
        return Status::bad_descriptor("read-only PTY master");
    }
    const auto endpoint = master->pty_endpoint;
    sched::OwedWakeBatch owed{scheduler->owed_wakes()};
    const auto applied = [&]() -> Result<u8>
    {
        const sched::TtyLock::Guard tty(scheduler->tty_lock());
        const Guard guard(lock);
        if (connection.ended)
        {
            return Status::no_device("connection ended");
        }
        if (!connection.opened_by(call.pid, call.euid))
        {
            return Status::permission("not the terminal opener");
        }
        return operation(*scheduler, endpoint, owed);
    }();
    if (applied && applied.value())
    {
        scheduler->wake_pty(endpoint, applied.value());
    }
    return applied.status();
}

Status begin_pty_field(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_pty_field record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    if (record.version != OK_WINDOW_PTY_FIELD_VERSION || record.field)
    {
        return Status::invalid_argument("PTY field record");
    }
    if (!native_module_user_range(call, argument, sizeof(record), true))
    {
        return Status::fault("PTY field answer");
    }
    ok_window_text_field field{sizeof(field), record.window, 0, OK_WINDOW_FIELD_BEGIN, 0, record.caret};
    const auto status = with_master(
        connection,
        call,
        record.master_fd,
        [&](sched::SchedulerState& scheduler, sched::private_pty::Handle master, sched::OwedWakeBatch&) -> Result<u8>
        {
            if (!scheduler.pty_recipient(master))
            {
                return Status::no_device("no eligible PTY recipient");
            }
            if (auto reserved = service.set_text_field(connection, field, true); !reserved)
            {
                return reserved;
            }
            auto* watch = scheduler.watch_pty(master, field.field, revoke_pty);
            if (!watch)
            {
                service.finish_field(connection, field, false);
                return Status::no_device("PTY group departed");
            }
            service.bind_pty(*watch);
            return u8{};
        }
    );
    // A failed reservation can still have ended the preceding field.
    wake();
    if (!status)
    {
        return status;
    }
    record.field = field.field;
    const auto stored = store(call, argument, record);
    const auto finished = run([&](Retired&) { return service.finish_field(connection, field, stored.ok()); });
    return stored ? finished : stored;
}

Status write_pty_text(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_pty_text record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    if (record.version != OK_WINDOW_PTY_FIELD_VERSION || !record.field || !record.length
        || record.length > sizeof(record.text))
    {
        return Status::invalid_argument("PTY text record");
    }
    const auto text = std::as_bytes(std::span{record.text, record.length});
    return with_master(
        connection,
        call,
        record.master_fd,
        [&](sched::SchedulerState& scheduler,
            sched::private_pty::Handle master,
            sched::OwedWakeBatch& owed) -> Result<u8>
        {
            if (!service.owns_pty_field(connection, record.field))
            {
                return Status::no_device("old PTY field");
            }
            return scheduler.enqueue_pty_text(master, record.field, text, owed);
        }
    );
}

Status text_field(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_text_field record{};
    if (auto status = load(call, argument, record); !status)
    {
        return status;
    }
    const bool activating = record.action == OK_WINDOW_FIELD_BEGIN;
    if (activating && !native_module_user_range(call, argument, sizeof(record), true))
    {
        return Status::fault("field answer");
    }
    const auto status = run(
        [&](Retired&)
        {
            if (!connection.ended && !connection.opened_by(call.pid, call.euid))
            {
                return Status::permission("not the field opener");
            }
            return service.set_text_field(connection, record, true);
        }
    );
    if (!status || !activating)
    {
        return status;
    }
    const auto stored = store(call, argument, record);
    const auto finished = run([&](Retired&) { return service.finish_field(connection, record, stored.ok()); });
    return stored ? finished : stored;
}

template <typename Record, typename Query>
i64 answer(const ModuleCall& call, uptr argument, Record record, Query&& query)
{
    auto status = load(call, argument, record);
    if (status)
    {
        const auto size = record.size;
        status = run([&](Retired&) { return query(record); });
        record.size = size;
        if constexpr (std::is_same_v<Record, ok_window_desktops>)
        {
            if (status && size < 8 + record.count * sizeof(ok_window_desktop_info))
            {
                return -OK_ENOSPC;
            }
        }
    }
    return result(status ? store(call, argument, record) : status);
}

Status get_title(Connection& connection, const ModuleCall& call, uptr argument)
{
    ok_window_title record{};
    auto status = load(call, argument, record);
    if (status)
    {
        status = run([&](Retired&) { return service.read_title(connection, record); });
    }
    return status ? store(call, argument, record) : status;
}

// A view keeps one buffer reference until the last copy and zap are done.
void close_view(PictureView& view)
{
    Retired retired{};
    {
        const Guard guard(lock);
        if (--view.references)
        {
            return;
        }
        service.unmap_buffer(*view.buffer, retired);
    }
    discard(retired);
    discard(&view);
}

bool compositor_file(const ModuleFile& file)
{
    return static_cast<const Connection*>(file.private_data)->role == OK_WINDOW_ROLE_COMPOSITOR;
}

class WindowNode final : public ModuleFileOperations
{
public:
    Status open(ModuleFile& file, const ModuleCall& call) override
    {
        auto* connection = make<Connection>();
        if (!connection)
        {
            return Status::no_memory("window connection");
        }
        auto* candidate = make<Account>();
        if (!candidate)
        {
            discard(connection);
            return Status::no_memory("window account");
        }
        candidate->pid = call.pid;
        const auto status = run(
            [&](Retired&)
            {
                if ((call.flags & module_call_window_service) && !service.pending_open(call.pid, call.euid))
                {
                    return Status::permission("expired service grant");
                }
                return service.open(*connection, call.euid, &file, candidate);
            }
        );
        if (connection->account != candidate)
        {
            discard(candidate);
        }
        if (!status)
        {
            discard(connection);
            return status;
        }
        file.private_data = connection;
        return status;
    }

    void release(ModuleFile& file) override
    {
        auto* connection = static_cast<Connection*>(file.private_data);
        static_cast<void>(run(
            [&](Retired& retired)
            {
                if (connection->role == OK_WINDOW_ROLE_COMPOSITOR && !connection->ended)
                {
                    decoders = {};
                }
                if (viewer == &file)
                {
                    viewer = nullptr;
                }
                service.close(*connection, retired);
                return Status::success();
            }
        ));
        discard(connection->snapshot);
        discard(connection);
    }

    i64 ioctl(ModuleFile& file, const ModuleCall& call, u32 command, uptr argument) override
    {
        auto& connection = *static_cast<Connection*>(file.private_data);
        {
            const Guard guard(lock);
            if (connection.ended)
            {
                return -OK_ENXIO;
            }
            if ((connection.service_role() || (!connection.role && command != OK_WINDOW_IOC_CONNECT))
                && !connection.opened_by(call.pid, call.euid))
            {
                return -OK_EPERM;
            }
        }
        // A request that only reads its record.
        const auto with = [&]<typename Record>(Record record, auto&& request)
        {
            const auto status = load(call, argument, record);
            return result(status ? run([&](Retired&) { return request(record); }) : status);
        };
        switch (command)
        {
            case OK_WINDOW_IOC_CONNECT:
                return with(
                    ok_window_connect{},
                    [&](const auto& record)
                    {
                        if (record.role != OK_WINDOW_ROLE_PROGRAM && !connection.opened_by(call.pid, call.euid))
                        {
                            return Status::permission("not the role opener");
                        }
                        const bool seat = !revoking && call.pid && display::seat().recent_holder() == call.pid;
                        return service.connect(connection, call.euid, record, seat);
                    }
                );
            case OK_WINDOW_IOC_RETIRE_SHELL:
            {
                ok_window_retire_shell record{};
                if (auto status = load(call, argument, record); !status)
                {
                    return result(status);
                }
                return result(run([&](Retired& retired) { return service.retire_shell(connection, record, retired); }));
            }
            case OK_WINDOW_IOC_DESIGNATE_SHELL:
            case OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD:
            {
                ok_window_designate record{};
                if (auto status = load(call, argument, record); !status)
                {
                    return result(status);
                }
                return result(run(
                    [&](Retired& retired)
                    { return service.designate(connection, record, retired, command == OK_WINDOW_IOC_DESIGNATE_SHELL); }
                ));
            }
            case OK_WINDOW_IOC_WRITE_PTY_TEXT:
                return result(write_pty_text(connection, call, argument));
            case OK_WINDOW_IOC_BEGIN_PTY_FIELD:
                return result(begin_pty_field(connection, call, argument));
            case OK_WINDOW_IOC_SET_TEXT_FIELD:
                return result(text_field(connection, call, argument));
            case OK_WINDOW_IOC_RETURN_KEY:
                return with(
                    ok_window_return_key{},
                    [&](const auto& record)
                    {
                        if (!connection.ended && !connection.opened_by(call.pid, call.euid))
                        {
                            return Status::permission("not the key endpoint");
                        }
                        return service.return_key(connection, record);
                    }
                );
            case OK_WINDOW_IOC_REPOSITION:
                return with(
                    ok_window_reposition{},
                    [&](const auto& record) { return service.reposition(connection, record); }
                );
            case OK_WINDOW_IOC_GET_TOPLEVEL:
                return answer(
                    call,
                    argument,
                    ok_window_toplevel{},
                    [&](auto& record) { return service.get_toplevel(connection, record); }
                );
            case OK_WINDOW_IOC_TASK:
                return with(ok_window_task{}, [&](const auto& record) { return service.task(connection, record); });
            case OK_WINDOW_IOC_SET_LAYER:
                return with(
                    ok_window_layer{},
                    [&](const auto& record) { return service.set_layer(connection, record); }
                );
            case OK_WINDOW_IOC_GET_BUDGET:
                return answer(
                    call,
                    argument,
                    ok_window_budget{},
                    [&](auto& record) { return service.get_budget(connection, record); }
                );
            case OK_WINDOW_IOC_GET_OUTPUT:
                return answer(
                    call,
                    argument,
                    ok_window_output{},
                    [&](auto& record) { return service.get_output(connection, record); }
                );
            case OK_WINDOW_IOC_GET_DESKTOPS:
                return answer(
                    call,
                    argument,
                    ok_window_desktops{},
                    [&](auto& record) { return service.get_desktops(connection, record); }
                );
            case OK_WINDOW_IOC_CREATE_DESKTOP:
                return result(create_desktop(connection, call, argument));
            case OK_WINDOW_IOC_END_DESKTOP:
                return result(run([&](Retired& retired)
                                  { return service.end_desktop(connection, argument, retired); }));
            case OK_WINDOW_IOC_SHOW_DESKTOP:
                return result(run([&](Retired&) { return service.show_desktop(connection, argument); }));
            case OK_WINDOW_IOC_CREATE_WINDOW:
                return result(create_window(connection, call, argument));
            case OK_WINDOW_IOC_DESTROY_WINDOW:
                return result(run([&](Retired& retired)
                                  { return service.destroy_window(connection, argument, retired); }));
            case OK_WINDOW_IOC_SET_WINDOW:
                return with(
                    ok_window_set{},
                    [&](const auto& record) { return service.set_window(connection, record); }
                );
            case OK_WINDOW_IOC_CREATE_BUFFER:
                return result(create_buffer(connection, call, argument));
            case OK_WINDOW_IOC_DESTROY_BUFFER:
                return result(run([&](Retired& retired)
                                  { return service.destroy_buffer(connection, argument, retired); }));
            case OK_WINDOW_IOC_PRESENT:
                return with(
                    ok_window_present{},
                    [&](const auto& record) { return service.present(connection, record); }
                );
            case OK_WINDOW_IOC_ACT:
                return with(ok_window_action{}, [&](const auto& record) { return service.act(connection, record); });
            case OK_WINDOW_IOC_SET_SCREEN:
                return with(
                    ok_window_screen{},
                    [&](const auto& record) { return service.set_screen(connection, record); }
                );
            case OK_WINDOW_IOC_SET_CLIPBOARD:
                return result(set_clipboard(connection, call, argument));
            case OK_WINDOW_IOC_GET_CLIPBOARD:
                return result(get_clipboard(connection, call, argument));
            case OK_WINDOW_IOC_GET_SCENE:
                return result(get_scene(connection, call, argument));
            case OK_WINDOW_IOC_FRAME_DONE:
                return with(
                    ok_window_frame{},
                    [&](const auto& record)
                    { return revoking ? Status::no_device("seat lost") : service.frame_done(connection, record); }
                );
            case OK_WINDOW_IOC_GET_TITLE:
                return result(get_title(connection, call, argument));
            case OK_WINDOW_IOC_LOCK:
                return result(run(
                    [&](Retired&)
                    {
                        const auto now = arch::monotonic_nanoseconds();
                        return now ? service.lock_desktop(connection, argument, now.value()) : now.status();
                    }
                ));
            case OK_WINDOW_IOC_UNLOCK:
                return result(run([&](Retired&) { return service.unlock_desktop(connection, argument); }));
            default:
                return -OK_ENOTTY;
        }
    }

    i64 read(ModuleFile& file, const ModuleCall& call, uptr address, usize size, u64&) override
    {
        std::array<ok_window_event, read_chunk> events{};
        auto& connection = *static_cast<Connection*>(file.private_data);
        constexpr usize stride = sizeof(ok_window_event);
        const usize room = size / stride;
        if (!room)
        {
            return -OK_EINVAL;
        }
        // Checked first: an event that was taken cannot be put back.
        const usize wanted = room < events.size() ? room : events.size();
        if (!native_module_user_range(call, address, wanted * stride, true))
        {
            return -OK_EFAULT;
        }
        const auto count = [&]
        {
            const Guard guard(lock);
            if ((connection.service_role() || (!connection.ended && service.private_input(connection)))
                && !connection.opened_by(call.pid, call.euid))
            {
                return Result<usize>{Status::permission("not the input endpoint")};
            }
            return service.read(connection, {events.data(), wanted});
        }();
        if (!count)
        {
            return result(count.status());
        }
        wake(); // A reader may have caught up with its input.
        const usize bytes = count.value() * stride;
        const auto copied = native_module_copy_to_user(call, address, events.data(), bytes);
        return copied ? static_cast<i64>(bytes) : result(copied);
    }

    u32 poll(ModuleFile& file, const ModuleCall* call) override
    {
        const auto& connection = *static_cast<const Connection*>(file.private_data);
        const Guard guard(lock);
        if ((connection.service_role() || (!connection.ended && service.private_input(connection)))
            && (!call || !connection.opened_by(call->pid, call->euid)))
        {
            return connection.ended || connection.opener_retired ? module_poll_hup : module_poll_err;
        }
        return (service.readable(connection) ? module_poll_in : 0U) | (connection.ended ? module_poll_hup : 0U);
    }

    i64 mmap(ModuleFile& file, const ModuleCall& call, const ModuleMapRequest& request, ModuleMapping& mapping) override
    {
        auto& connection = *static_cast<Connection*>(file.private_data);
        const bool write = request.protection & OK_PROT_WRITE;
        {
            const Guard guard(lock);
            if (connection.service_role() && !connection.ended && !connection.opened_by(call.pid, call.euid))
            {
                return -OK_EPERM;
            }
            if (!compositor_file(file))
            {
                auto buffer = service.map_buffer(connection, request.offset, request.length, write);
                if (!buffer)
                {
                    return result(buffer.status());
                }
                auto& picture = *buffer.value();
                const bool reserved = picture.service_instance && !picture.mappings;
                ++picture.mappings;
                mapping = {&picture, 0, false, reserved};
                return 0;
            }
        }
        if (!user::native::zap_module_file_mappings)
        {
            return -OK_ENXIO;
        }
        auto* view = make<PictureView>();
        if (!view)
        {
            return -OK_ENOMEM;
        }
        i64 error = -OK_ENXIO;
        {
            const Guard guard(lock);
            if (!revoking && connection.opened_by(call.pid, call.euid))
            {
                auto buffer = service.map_buffer(connection, request.offset, request.length, write);
                if (buffer)
                {
                    *view = {buffer.value(), 1};
                    viewer = &file;
                    mapping = {view, 0, true};
                    return 0;
                }
                error = result(buffer.status());
            }
        }
        discard(view);
        return error;
    }

    i64 fault(ModuleFile& file, void* object, u64 page, ModuleFault& fault) override
    {
        auto* mapped = static_cast<Buffer*>(object);
        if (compositor_file(file))
        {
            const Guard guard(lock);
            const auto& view = *static_cast<const PictureView*>(object);
            mapped = view.buffer;
            if (page < mapped->pages && (revoking || static_cast<const Connection*>(file.private_data)->ended))
            {
                fault = {zero_page, memory::MappingAttribute::cached};
                return 0;
            }
        }
        const auto& buffer = *mapped;
        if (page >= buffer.pages)
        {
            return -OK_EFAULT;
        }
        auto frame = kernel_memory().page_of(page_entry(buffer, static_cast<usize>(page)));
        if (!frame)
        {
            return result(frame.status());
        }
        fault = {frame.value(), memory::MappingAttribute::cached};
        return 0;
    }

    void map_open(ModuleFile& file, void* object) override
    {
        const Guard guard(lock);
        if (compositor_file(file))
        {
            ++static_cast<PictureView*>(object)->references;
            return;
        }
        auto& picture = *static_cast<Buffer*>(object);
        ++picture.mappings;
        Service::duplicate_mapping(picture);
    }

    void map_close(ModuleFile& file, void* object) override
    {
        if (compositor_file(file))
        {
            close_view(*static_cast<PictureView*>(object));
            return;
        }
        static_cast<void>(run(
            [&](Retired& retired)
            {
                auto& picture = *static_cast<Buffer*>(object);
                --picture.mappings;
                service.unmap_buffer(picture, retired);
                return Status::success();
            }
        ));
    }
};

constinit WindowNode node{};

// The seat's input while a compositor is connected.
class SeatInput final : public display::InputTaker
{
public:
    bool takes() override
    {
        const Guard guard(lock);
        return service.takes_input() && !revoking;
    }

    void seat_lost(u32 pending, bool blanked) override
    {
        // Redirect faults first. Keep the scene until every translation is gone.
        const ModuleFile* mapped{};
        {
            const Guard guard(lock);
            mapped = viewer;
            revoking = true;
        }
        if (mapped && !user::native::zap_module_file_mappings(mapped))
        {
            retry_ = true;
            pending_ = pending;
            blanked_ = blanked;
            return;
        }
        {
            const Guard guard(lock);
            viewer = nullptr;
            revoking = false;
            service.seat_lost(pending, blanked); // Its connection ends: its faults stay redirected.
            decoders = {};
        }
        retry_ = false;
        wake();
    }

    u64 blanks(u64 nanoseconds) override
    {
        if (retry_)
        {
            seat_lost(pending_, blanked_);
        }
        u64 generation{};
        {
            const Guard guard(lock);
            service.tick(nanoseconds);
            generation = revoking ? 0 : service.cover(nanoseconds);
        }
        wake();
        return generation;
    }

    void retirement_blanked(u32 displays) override
    {
        if (retry_)
        {
            pending_ &= ~displays;
            blanked_ = true;
        }
        {
            const Guard guard(lock);
            service.retirement_blanked(displays);
        }
        wake();
    }

    void blanked(u64 generation, bool performed) override
    {
        {
            const Guard guard(lock);
            service.confirm_cover(generation, performed);
        }
        wake();
    }

    Result<bool> begin_present(u32 display, u32 serial) override
    {
        const Guard guard(lock);
        return revoking ? Result<bool>{false} : service.begin_present(display, serial);
    }

    void presented(u32 display, u32 serial) override
    {
        const Guard guard(lock);
        service.presented(display, serial);
    }

    void input_lost(u32 device, u64 now_ns) override
    {
        const Guard guard(lock);
        decoders[device] = {};
        service.input_lost(device, static_cast<u32>(now_ns / 1'000'000));
    }

    bool input(
        u32 device,
        std::span<const ok_input_event> events,
        const std::array<display::InputAxis, 2>& axes
    ) override
    {
        const Guard guard(lock);
        if (!service.takes_input() || revoking)
        {
            return false;
        }
        for (const auto& event : events)
        {
            decoders[device].feed(service, event, axes, device);
        }
        return true;
    }

    void finish_input() override
    {
        wake();
    }

private:
    bool retry_{};
    u32 pending_{};
    bool blanked_{};
};

constinit SeatInput seat_input{};
} // namespace

bool reserved_open(u32 pid, u32 uid)
{
    const Guard guard(lock);
    return service.pending_open(pid, uid);
}

void retire_process(u64 pid)
{
    static_cast<void>(run(
        [&](Retired& retired)
        {
            service.retire_process(static_cast<u32>(pid), retired);
            return Status::success();
        }
    ));
}

Status start_service()
{
    const auto* frames = kernel_memory().frames();
    if (!frames)
    {
        return Status::not_initialized("the window service needs kernel memory");
    }
    if (frames->page_size() != buffer_page_size)
    {
        return Status::unsupported("window buffers need 4 KiB pages");
    }
    // The revocation page shares the half-RAM allowance with picture storage.
    const usize total = frames->total_frames();
    service.limit({total / 2 ? total / 2 - 1 : 0, total / 4, total / 8});
    auto& files = fs::kernel_module_files;
    auto region =
        files.register_region(fs::kernel_file_slot, fs::window_major, fs::window_minor, 1, "window", node, nullptr);
    if (!region)
    {
        return region.status();
    }
    auto page = kernel_memory().allocate_pages(memory::kernel_memory_slot, 0, memory::AllocationContext::kernel);
    if (!page)
    {
        static_cast<void>(files.unregister_region(fs::kernel_file_slot, region.value()));
        return page.status();
    }
    zero_page = page.value();
    // Anyone may open it: what a connection may do depends on its role.
    auto status = files.add_node(fs::kernel_file_slot, region.value(), fs::window_minor, "windows", 0666);
    if (!status)
    {
        static_cast<void>(kernel_memory().put_pages(zero_page));
        static_cast<void>(files.unregister_region(fs::kernel_file_slot, region.value()));
        return status;
    }
    display::seat().set_input_taker(seat_input);
    return status;
}
} // namespace ok::window
