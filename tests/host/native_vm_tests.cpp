// Test the actual native VM transaction code with a fault-injectable backend.
// No hardware address space or process isolation is exercised by this binary.
#ifndef OK_ENABLE_TEST_POINTS
#define OK_ENABLE_TEST_POINTS
#endif
#define OK_HOSTED_REMAP
#define OK_PROCESS_COST_MODEL 1
#ifdef OK_HOSTED_VM_ONLY
// The VM fixture reaches private retirement and mapping state in these units.
#include "../../src/user/runtime.cpp"
#include "../../src/user/runtime/diagnostics.cpp"
#include "../../src/user/runtime/loader.cpp"
#include "../../src/user/runtime/module_files.cpp"
#include "../../src/user/runtime/smp.cpp"
#include "../../src/user/runtime/vm.cpp"

// entry.cpp owns System V shared memory. No segment is ever attached here.
namespace ok::user::native::runtime_detail
{
void sysv_unmap(sched::ProcessResources&, uptr, usize)
{
}

void sysv_mapped(sched::ProcessResources&, ipc::sysv::Attachment&, uptr)
{
    __builtin_abort();
}
} // namespace ok::user::native::runtime_detail
#else
#include "native_runtime_units.hpp"
#endif
#ifdef OK_MEMORY_PRESSURE
#include "hosted_race.hpp"
#endif

#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <utility>

using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;

namespace ok::user::native
{
struct MappingPagesFaultProbe
{
    static usize set_frame_pages(MappingPages& pages, usize count)
    {
        return std::exchange(pages.frame_pages_, count);
    }
};

struct SharedMemoryFilesFaultProbe
{
    static void final_release(SharedMemoryFiles& files, bool refuse)
    {
        files.refuse_final_release_ = refuse;
    }
};

struct NativePagePoolFaultProbe
{
    static void all_releases(NativePagePool& pool, bool refuse)
    {
        pool.refuse_all_reference_releases_ = refuse;
    }

    static void exact_release(NativePagePool& pool, memory::PhysicalFrame frame, usize count)
    {
        pool.refused_reference_ = frame;
        pool.refuse_reference_releases_ = count;
    }
};
} // namespace ok::user::native

// This fixture has no scheduler. These symbols satisfy the origin table's
// cold failure path.
namespace ok::sched
{
__attribute__((noinline)) ThreadControlBlock* SchedulerState::find_thread(ProcessId, ThreadId)
{
    return nullptr;
}

__attribute__((noinline)) ProcessControlBlock* SchedulerState::find(ProcessId)
{
    return nullptr;
}

__attribute__((noinline)) OpenFileDescription* SchedulerState::open_description(u16)
{
    return nullptr;
}

__attribute__((noinline)) void SchedulerState::settle_waits(const ProcessControlBlock&) const
{
}

// Descriptor reservations are never created here; the TCP runtime's cold
// retirement path only needs these symbols to link.
__attribute__((noinline)) Status SchedulerState::release_description(u16)
{
    return Status::unsupported("no scheduler");
}

__attribute__((noinline)) Status DescriptorReservation::cancel()
{
    return {};
}

DescriptorReservation::~DescriptorReservation() = default;
} // namespace ok::sched

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace mock
{
struct Space
{
    bool live{};
    u32 generation{};
    hw::MappingView pages;
};

// The model backend keeps a fixed slot table so exhaustion stays testable.
constexpr usize slot_count = 16;
std::array<Space, slot_count> spaces;
bool fail_create{};
bool fail_update{};
uptr fail_update_root{};
memory::PhysicalFrame pin_on_update{};
bool refuse_restore{};
usize updates{}, changed{}, removed{};
bool fail_all_retirement{};
uptr fail_destroy_root{};

usize live_spaces()
{
    usize count = 0;
    for (const auto& space : spaces)
    {
        count += space.live;
    }
    return count;
}

const hw::PageMapping* page(const hw::AddressSpace& space, uptr address)
{
    for (const auto& page : spaces[space.slot].pages)
    {
        if (page.flags && page.virtual_address == address)
        {
            return &page;
        }
    }
    return nullptr;
}

usize used_frames()
{
    return native::page_pool.user_count();
}
} // namespace mock

// Nothing in this model reclaims a busy cache, so its bounded wait only links.
namespace ok::arch
{
// System V detach timestamps share this stationary clock.
Result<time::EpochTime> realtime()
{
    return time::EpochTime{};
}

Result<u64> monotonic_nanoseconds()
{
    return u64{1};
}
} // namespace ok::arch

namespace ok::interrupt
{
void serve_local_interrupts()
{
}

void lock_kernel_serving_interrupts()
{
    smp::kernel_lock.lock();
}
} // namespace ok::interrupt

namespace ok::arch::execution
{
Result<AddressSpace> create_space(MappingView mappings)
{
    if (mock::fail_create)
    {
        return Status::no_memory("injected page-table allocation failure");
    }
    for (usize index = 0; index < mock::spaces.size(); ++index)
    {
        auto& space = mock::spaces[index];
        if (space.live)
        {
            continue;
        }
        space.pages = mappings;
        space.live = true;
        ++space.generation;
        return AddressSpace{index + 1, static_cast<u32>(index), space.generation};
    }
    return Status::no_memory("mock page-table slots exhausted");
}

// The records are this backend's translations. They must be what the runtime
// says they were, and pages that change must not be driver-backed ones.
Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    if (mock::fail_update || mock::fail_update_root == space.root)
    {
        return Status::no_memory("injected leaf-table allocation failure");
    }
    CHECK(space.slot < mock::spaces.size());
    auto& storage = mock::spaces[space.slot];
    CHECK(storage.live && storage.generation == space.generation && space.root == space.slot + 1);
    CHECK(storage.pages.records == previous.records && storage.pages.count == previous.count);
    CHECK(next.valid() && !next.empty());
    for (usize index = 1; index < next.count; ++index)
    {
        CHECK(next.records[index - 1].virtual_address < next.records[index].virtual_address);
    }
    if (mock::pin_on_update.owner)
    {
        CHECK(native::page_pool.pin(mock::pin_on_update));
        mock::pin_on_update = {};
        mock::fail_update = mock::refuse_restore;
    }
    mock::changed = previous.change ? previous.change->inserted : next.size();
    mock::removed = previous.change ? previous.change->removed : previous.size();
    storage.pages = next;
    ++mock::updates;
    return Status::success();
}

// Records with access are the mock translation.
bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    if (size == 0)
    {
        return true;
    }
    if (address < user_begin || address >= user_end || size > user_end - address)
    {
        return false;
    }
    for (uptr page = address & ~(page_size - 1); page < address + size; page += page_size)
    {
        const auto* record = mock::page(space, page);
        if (!record || !(record->flags & (write ? page_write : page_read)))
        {
            return false;
        }
    }
    return true;
}

Status destroy_space(AddressSpace& space)
{
    if (mock::fail_all_retirement || space.root == mock::fail_destroy_root)
    {
        return Status::busy("injected retirement failure");
    }
    CHECK(space.slot < mock::spaces.size());
    auto& storage = mock::spaces[space.slot];
    CHECK(storage.live && storage.generation == space.generation && space.root == space.slot + 1);
    storage.live = false;
    storage.pages = {};
    space = {};
    return Status::success();
}
} // namespace ok::arch::execution

struct Fixture
{
    sched::ProcessResources resources;

    Fixture()
    {
        CHECK(mock::live_spaces() == 0 && mock::used_frames() == 0);
        CHECK(native::allocate(resources.native_pages, hw::user_begin, hw::page_read | hw::page_execute));
        CHECK(native::allocate(resources.native_pages, hw::user_end - hw::page_size, hw::page_read | hw::page_write));
        auto space = native::create_page_space(resources.native_pages);
        CHECK(space);
        resources.native_space = space.value();
        CHECK(native::page_memory_map(resources.native_pages, resources.memory));
    }

    ~Fixture()
    {
        native::release(resources.native_space, resources.native_pages);
#ifdef OK_MEMORY_PRESSURE
        if (!native::runtime_failure || mock::live_spaces() || mock::used_frames())
        {
            const auto message = native::runtime_failure.message();
            std::fprintf(
                stderr,
                "after retirement %zu spaces %zu frames %.*s\n",
                mock::live_spaces(),
                mock::used_frames(),
                int(message.size()),
                message.data()
            );
        }
#endif
        CHECK(mock::live_spaces() == 0 && mock::used_frames() == 0);
    }

    Result<uptr> map(usize length, uptr hint = 0, uptr protection = 3)
    {
        return native::native_mmap(resources, hint, length, protection, 0x22 | posix::map_POPULATE, ~uptr{0}, 0);
    }
};

// The file provider deliberately returns short reads, then can fail after one
// successful read. The VM must stage all bytes before publishing a replacement.
struct FileNode final : fs::Node
{
    std::array<std::byte, 2 * hw::page_size + 37> bytes{};
    mutable usize reads{};
    usize fail_read{};

    FileNode()
    {
        for (usize i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = std::byte{static_cast<unsigned char>((i * 17 + 23) & 0xff)};
        }
    }

    std::string_view name() const override
    {
        return "file-mapping-fixture";
    }

    fs::Metadata metadata() const override
    {
        fs::Metadata result;
        result.size = bytes.size();
        return result;
    }

    Result<fs::FileBuffer> read(usize offset, usize count) const override
    {
        if (++reads == fail_read)
        {
            return Status::io_error("injected file read failure");
        }
        fs::FileBuffer result;
        if (offset >= bytes.size())
        {
            return result;
        }
        result.size = count < 509 ? count : 509;
        if (result.size > bytes.size() - offset)
        {
            result.size = bytes.size() - offset;
        }
        for (usize i = 0; i < result.size; ++i)
        {
            result.data[i] = bytes[offset + i];
        }
        return result;
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported("unused");
    }

    fs::Node* lookup(std::string_view) override
    {
        return nullptr;
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported("unused");
    }

    Status chmod(u32) override
    {
        return Status::unsupported("unused");
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported("unused");
    }
};

// Stage then build: a sibling's munmap and mmap that run while a file
// mapping stages its bytes (here from inside the provider read, which runs
// outside mm) are part of the records the mapping is then built from. A
// candidate copied before the staging would resurrect the unmapped page on a
// released frame and drop the sibling's new page.
struct SiblingFileNode final : fs::Node
{
    FileNode file;
    void (*sibling)(void*){};
    void* context{};
    mutable bool ran{};

    std::string_view name() const override
    {
        return file.name();
    }

    fs::Metadata metadata() const override
    {
        return file.metadata();
    }

    Result<fs::FileBuffer> read(usize offset, usize count) const override
    {
        if (!ran && sibling)
        {
            ran = true;
            sibling(context);
        }
        return file.read(offset, count);
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported("unused");
    }

    fs::Node* lookup(std::string_view) override
    {
        return nullptr;
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported("unused");
    }

    Status chmod(u32) override
    {
        return Status::unsupported("unused");
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported("unused");
    }
};

void check_mmap_staging_builds_from_current_records()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    const auto unmapped = fixture.map(hw::page_size, hw::user_begin + 0x40000);
    CHECK(unmapped && unmapped.value() == hw::user_begin + 0x40000);
    const auto users = native::page_pool.user_count();

    struct Sibling
    {
        sched::ProcessResources* resources;
        uptr unmap;
        uptr map;
        Result<uptr> mapped{Status::not_found()};
    } sibling{&resources, unmapped.value(), hw::user_begin + 0x50000};

    SiblingFileNode node;
    node.context = &sibling;
    node.sibling = [](void* raw)
    {
        auto& work = *static_cast<Sibling*>(raw);
        CHECK(!work.resources->mm.held());
        CHECK(native::native_munmap(*work.resources, work.unmap, hw::page_size));
        work.mapped =
            native::native_mmap(*work.resources, work.map, hw::page_size, 3, 0x22 | posix::map_POPULATE, ~uptr{0}, 0);
    };
    const uptr start = hw::user_begin + 0x60000;
    auto mapped = native::native_mmap(resources, start, hw::page_size, 3, 0x2, 4, 0, &node, node.file.bytes.size());
    CHECK(node.ran && mapped && mapped.value() == start);
    CHECK(sibling.mapped && sibling.mapped.value() == sibling.map);
    CHECK(!mock::page(resources.native_space, sibling.unmap));
    CHECK(mock::page(resources.native_space, sibling.map));
    const auto* page = mock::page(resources.native_space, start);
    CHECK(page);
    const auto* bytes = reinterpret_cast<const unsigned char*>(page->physical_address);
    for (usize i = 0; i < hw::page_size; ++i)
    {
        CHECK(bytes[i] == static_cast<unsigned char>(node.file.bytes[i]));
    }
    // One page left, two arrived: every record owns exactly its own frame.
    CHECK(native::page_pool.user_count() == users + 1);
    for (const auto& record : resources.native_pages)
    {
        CHECK(native::page_pool.reference_count(record.physical_address) == 1);
    }
    CHECK(!resources.mm.held());
}

void check_private_file_mapping()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    FileNode file;
    const uptr start = hw::user_begin + 0x10000;
    const usize offset = hw::page_size;
    const usize length = hw::page_size + 100;
    native::process_cost = {};
    auto mapped = native::native_mmap(resources, start, length, 3, 0x2, 4, offset, &file, file.bytes.size());
    CHECK(mapped && mapped.value() == start);
    CHECK(file.reads > 2 && mock::used_frames() == 4);
    CHECK(native::process_cost.zero_bytes == hw::page_size - 37);
    auto* first = reinterpret_cast<unsigned char*>(mock::page(resources.native_space, start)->physical_address);
    auto* last =
        reinterpret_cast<unsigned char*>(mock::page(resources.native_space, start + hw::page_size)->physical_address);
    for (usize i = 0; i < hw::page_size; ++i)
    {
        CHECK(first[i] == static_cast<unsigned char>(file.bytes[offset + i]));
    }
    for (usize i = 0; i < 37; ++i)
    {
        CHECK(last[i] == static_cast<unsigned char>(file.bytes[2 * hw::page_size + i]));
    }
    for (usize i = 37; i < hw::page_size; ++i)
    {
        CHECK(last[i] == 0);
    }
    first[0] = 0xa5;
    file.bytes[offset] = std::byte{0x5a};
    CHECK(first[0] == 0xa5);
    CHECK(
        native::native_mmap(resources, 0, hw::page_size, 3, 0x2, 4, offset + 1, &file, file.bytes.size())
            .status()
            .code()
        == StatusCode::invalid_argument
    );
    // A page wholly beyond EOF is staged inaccessible; a mapping may not start there.
    auto beyond =
        native::native_mmap(resources, 0, 2 * hw::page_size, 3, 0x2, 4, 2 * hw::page_size, &file, file.bytes.size());
    CHECK(
        beyond && mock::page(resources.native_space, beyond.value())
        && !mock::page(resources.native_space, beyond.value() + hw::page_size)
    );
    CHECK(native::native_munmap(resources, beyond.value(), 2 * hw::page_size));
    CHECK(
        native::native_mmap(resources, 0, hw::page_size, 3, 0x2, 4, 3 * hw::page_size, &file, file.bytes.size())
            .status()
            .code()
        == StatusCode::unsupported
    );
    CHECK(
        native::native_mmap(resources, 0, hw::page_size, 3, 0x2, 4, 0, nullptr, file.bytes.size()).status().code()
        == StatusCode::bad_descriptor
    );

    const auto old_space = resources.native_space;
    const usize old_frames = mock::used_frames();
    file.reads = 0;
    file.fail_read = 2;
    CHECK(
        native::native_mmap(resources, start, length, 3, 0x12, 4, offset, &file, file.bytes.size()).status().code()
        == StatusCode::io_error
    );
    CHECK(file.reads == 2 && mock::used_frames() == old_frames);
    CHECK(resources.native_space.root == old_space.root && resources.native_space.generation == old_space.generation);
    CHECK(first[0] == 0xa5 && last[37] == 0);
    file.fail_read = 0;
    auto replaced = native::native_mmap(resources, start, length, 3, 0x12, 4, offset, &file, file.bytes.size());
    CHECK(replaced && replaced.value() == start && mock::used_frames() == old_frames);
    first = reinterpret_cast<unsigned char*>(mock::page(resources.native_space, start)->physical_address);
    CHECK(first[0] == 0x5a);
}

void check_short_private_file_mapping()
{
    Fixture fixture;
    FileNode file;
    auto mapped = native::native_mmap(fixture.resources, 0, 1, 1, 0x2, 4, 0, &file, file.bytes.size());
    CHECK(mapped);
    auto* page = reinterpret_cast<const unsigned char*>(
        mock::page(fixture.resources.native_space, mapped.value())->physical_address
    );
    for (usize i = 0; i < hw::page_size; ++i)
    {
        CHECK(page[i] == static_cast<unsigned char>(file.bytes[i]));
    }

    auto eof = native::native_mmap(fixture.resources, 0, 1, 1, 0x2, 4, 2 * hw::page_size, &file, file.bytes.size());
    CHECK(eof);
    auto* tail = reinterpret_cast<const unsigned char*>(
        mock::page(fixture.resources.native_space, eof.value())->physical_address
    );
    for (usize i = 0; i < 37; ++i)
    {
        CHECK(tail[i] == static_cast<unsigned char>(file.bytes[2 * hw::page_size + i]));
    }
    for (usize i = 37; i < hw::page_size; ++i)
    {
        CHECK(tail[i] == 0);
    }
}

// A Linux dynamic loader reserves a library's whole span with one private
// file mapping (possibly past EOF), maps each segment over it with MAP_FIXED,
// zero-fills the tail anonymously and seals RELRO with mprotect. Executable
// protection exists for Linux-personality processes only and never with write.
void check_linux_executable_and_eof_mappings()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    FileNode file;
    constexpr uptr prot_exec = 4;
    CHECK(
        native::native_mmap(resources, 0, hw::page_size, 1 | prot_exec, 0x2, 4, 0, &file, file.bytes.size())
            .status()
            .code()
        == StatusCode::invalid_argument
    );
    CHECK(
        native::native_mprotect(resources, hw::user_begin, hw::page_size, 1 | prot_exec).code()
        == StatusCode::invalid_argument
    );
    resources.personality = sched::UserPersonality::linux;
    const usize frames = mock::used_frames();
    auto span =
        native::native_mmap(resources, 0, 5 * hw::page_size, 1 | prot_exec, 0x2, 4, 0, &file, file.bytes.size());
    CHECK(span);
    const uptr base = span.value();
    for (usize i = 0; i < 3; ++i)
    {
        const auto* mapped = mock::page(resources.native_space, base + i * hw::page_size);
        CHECK(mapped && mapped->flags == (hw::page_read | hw::page_execute));
        CHECK(
            reinterpret_cast<const unsigned char*>(mapped->physical_address)[5]
            == static_cast<unsigned char>(file.bytes[i * hw::page_size + 5])
        );
    }
    CHECK(
        !mock::page(resources.native_space, base + 3 * hw::page_size)
        && !mock::page(resources.native_space, base + 4 * hw::page_size)
    );
    CHECK(mock::used_frames() == frames + 5);
    // The data segment: a fixed private remap read/write, then an anonymous tail.
    auto data = native::native_mmap(
        resources,
        base + 2 * hw::page_size,
        2 * hw::page_size,
        3,
        0x12,
        4,
        2 * hw::page_size,
        &file,
        file.bytes.size()
    );
    CHECK(data && data.value() == base + 2 * hw::page_size);
    CHECK(mock::page(resources.native_space, base + 2 * hw::page_size)->flags == (hw::page_read | hw::page_write));
    CHECK(!mock::page(resources.native_space, base + 3 * hw::page_size));
    auto tail = native::native_mmap(
        resources,
        base + 3 * hw::page_size,
        2 * hw::page_size,
        3,
        0x32 | posix::map_POPULATE,
        ~uptr{0},
        0
    );
    CHECK(
        tail && mock::page(resources.native_space, base + 4 * hw::page_size)->flags == (hw::page_read | hw::page_write)
    );
    CHECK(mock::used_frames() == frames + 5);
    // RELRO seal, then executable protections and W^X.
    CHECK(native::native_mprotect(resources, base + 2 * hw::page_size, hw::page_size, 1));
    CHECK(native::native_mprotect(resources, base + 3 * hw::page_size, hw::page_size, prot_exec));
    CHECK(mock::page(resources.native_space, base + 3 * hw::page_size)->flags == (hw::page_read | hw::page_execute));
    const auto before = resources.native_space;
    CHECK(native::native_mprotect(resources, base, hw::page_size, 7).code() == StatusCode::denied);
    CHECK(native::native_mmap(resources, 0, hw::page_size, 7, 0x22, ~uptr{0}, 0).status().code() == StatusCode::denied);
    CHECK(native::same_space(resources.native_space, before));
    CHECK(mock::page(resources.native_space, base)->flags == (hw::page_read | hw::page_execute));
    CHECK(native::native_munmap(resources, base, 5 * hw::page_size));
    CHECK(mock::used_frames() == frames);
}

void check_map_protect_unmap()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto mapped = fixture.map(3 * hw::page_size);
    CHECK(mapped && resources.native_pages.size() == 5 && mock::used_frames() == 5);
    const uptr address = mapped.value();
    auto* first = reinterpret_cast<unsigned char*>(mock::page(resources.native_space, address)->physical_address);
    for (usize i = 0; i < hw::page_size; ++i)
    {
        CHECK(first[i] == 0);
    }
    first[0] = 71;
    CHECK(native::native_mprotect(resources, address, 1, 1));
    CHECK(mock::page(resources.native_space, address)->flags == 1);
    CHECK(!resources.memory.allows_user_access(address, 1, memory::page_write));
    CHECK(native::native_mprotect(resources, address, hw::page_size, 0));
    CHECK(mock::page(resources.native_space, address) == nullptr);
    CHECK(mock::used_frames() == 5 && resources.native_pages.size() == 5);
    CHECK(!resources.memory.allows_user_access(address, 1, memory::page_read));
    CHECK(native::native_mprotect(resources, address, hw::page_size, 3));
    CHECK(mock::page(resources.native_space, address)->physical_address == reinterpret_cast<uptr>(first));
    CHECK(first[0] == 71);
    CHECK(native::native_munmap(resources, address + hw::page_size, hw::page_size));
    CHECK(mock::page(resources.native_space, address + hw::page_size) == nullptr);
    CHECK(resources.native_pages.size() == 4 && mock::used_frames() == 4);
    const auto previous = resources.native_space;
    CHECK(native::native_mprotect(resources, address, 3 * hw::page_size, 1).code() == StatusCode::no_memory);
    CHECK(resources.native_space.root == previous.root && resources.native_space.generation == previous.generation);
    CHECK(mock::page(resources.native_space, address)->flags == 3);
    CHECK(native::native_munmap(resources, address, 3 * hw::page_size));
    CHECK(resources.native_pages.size() == 2 && mock::used_frames() == 2);
    CHECK(native::native_munmap(resources, address, 3 * hw::page_size));
    auto fresh = fixture.map(hw::page_size, address);
    CHECK(fresh && fresh.value() == address);
    auto* zero = reinterpret_cast<unsigned char*>(mock::page(resources.native_space, address)->physical_address);
    CHECK(zero[0] == 0);
}

void check_validation_and_capacity()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    const auto original = resources.native_space;
    CHECK(fixture.map(0).status().code() == StatusCode::invalid_argument);
    CHECK(fixture.map(~usize{0}).status().code() == StatusCode::invalid_argument);
    CHECK(fixture.map(native::Pages::capacity * hw::page_size).status().code() == StatusCode::no_memory);
    CHECK(!fixture.map(hw::page_size, 0, 2));
    CHECK(!fixture.map(hw::page_size, 0, 5));
    CHECK(!native::native_mmap(resources, 0, 4096, 3, 0x32, ~uptr{0}, 0));
    CHECK(!native::native_mmap(resources, hw::user_begin + 1, 4096, 3, 0x32, ~uptr{0}, 0));
    CHECK(!native::native_mmap(resources, 0, 4096, 3, 0x22, 0, 0));
    CHECK(!native::native_mmap(resources, 0, 4096, 3, 0x22, ~uptr{0}, 4096));
    CHECK(!native::native_mprotect(resources, hw::user_begin + 1, 4096, 1));
    CHECK(!native::native_munmap(resources, hw::user_end - 4096, 8192));
    CHECK(resources.native_space.root == original.root && mock::used_frames() == 2);
    auto collision = fixture.map(4096, hw::user_begin);
    CHECK(collision && collision.value() != hw::user_begin);
    auto all = fixture.map(200 * hw::page_size);
    CHECK(all && resources.native_pages.size() == 203);
    CHECK(
        fixture.map(native::page_pool.user_capacity_count() * hw::page_size).status().code() == StatusCode::no_memory
    );
    CHECK(mock::used_frames() == 203);
    CHECK(native::native_munmap(resources, all.value(), 200 * hw::page_size));
    CHECK(mock::used_frames() == 3);
    CHECK(fixture.map(4096));
}

// The main stack: grown by an access below it, within its limit, away from its
// neighbour and inside the memory limit; refused otherwise with no change.
void check_stack_growth()
{
    Fixture fixture;
    auto& r = fixture.resources;
    const uptr top = hw::user_end - hw::page_size;
    hw::Trap trap{};
    trap.kind = hw::TrapKind::page_fault;
    const auto touch = [&](uptr address)
    {
        trap.fault_address = address;
        return native::resolve_user_fault(r, trap, r.mm.translation_sequence.load());
    };
    // Without a stack nothing grows.
    CHECK(!touch(top - 8) && r.native_pages.size() == 2);
    r.stack_begin = top;
    r.stack_end = hw::user_end;
    CHECK(native::stack_floor(r) == hw::user_end - 8 * 1024 * 1024);
    r.limits.stack.current = 100 * hw::page_size + 5;
    CHECK(native::stack_floor(r) == hw::user_end - 100 * hw::page_size);
    // One page below: a batch of sixteen, zeroed and writable.
    CHECK(touch(top - 8) && r.stack_begin == top - 16 * hw::page_size && r.native_pages.size() == 18);
    CHECK(mock::page(r.native_space, r.stack_begin)->flags == (hw::page_read | hw::page_write));
    CHECK(*reinterpret_cast<const u64*>(mock::page(r.native_space, top - hw::page_size)->physical_address) == 0);
    // Far below: down to the page of the access.
    CHECK(touch(top - 60 * hw::page_size + 1) && r.stack_begin == top - 60 * hw::page_size);
    // A refused table or memory limit changes nothing.
    const auto pages = r.native_pages.size();
    const auto frames = mock::used_frames();
    mock::fail_update = true;
    CHECK(!touch(r.stack_begin - 1));
    mock::fail_update = false;
    r.limits.address_space.current = (pages + 10) * hw::page_size;
    CHECK(!touch(r.stack_begin - 12 * hw::page_size + 1) && native::runtime_failure);
    // Room for less than a batch: only the page of the access.
    const auto held = r.stack_begin;
    CHECK(touch(held - 1) && r.stack_begin == held - hw::page_size);
    CHECK(native::native_munmap(r, r.stack_begin, hw::page_size));
    r.stack_begin = held;
    r.limits.address_space.current = ~u64{0};
    CHECK(r.native_pages.size() == pages && mock::used_frames() == frames);
    CHECK(r.stack_begin == top - 60 * hw::page_size);
    // The last batch ends at the limit; below it the access fails.
    CHECK(!touch(native::stack_floor(r) - 1));
    CHECK(touch(native::stack_floor(r) + 30 * hw::page_size) && touch(r.stack_begin - 1) && touch(r.stack_begin - 1));
    CHECK(r.stack_begin == native::stack_floor(r) && !touch(r.stack_begin - 1));
    // Raising the limit makes room, up to the gap above a mapping.
    r.limits.stack.current = 1000 * hw::page_size;
    const uptr neighbour = r.stack_begin - 300 * hw::page_size;
    CHECK(fixture.map(hw::page_size, neighbour).value() == neighbour);
    CHECK(!touch(neighbour + 256 * hw::page_size));
    CHECK(touch(neighbour + 257 * hw::page_size) && r.stack_begin == neighbour + 257 * hw::page_size);
    CHECK(!touch(r.stack_begin - 1));
    // A closed end does not grow.
    CHECK(native::native_munmap(r, neighbour, hw::page_size));
    CHECK(native::native_mprotect(r, r.stack_begin, hw::page_size, 0) && !touch(r.stack_begin - 1));
    CHECK(native::native_mprotect(r, r.stack_begin, hw::page_size, 3));
    // A hint into the stack or its gap is not taken; below the gap it is.
    const uptr guarded = r.stack_begin - native::stack_gap;
    const auto moved = fixture.map(2 * hw::page_size, guarded - hw::page_size);
    CHECK(
        moved && moved.value() < guarded - hw::page_size && native::native_munmap(r, moved.value(), 2 * hw::page_size)
    );
    CHECK(fixture.map(hw::page_size, guarded - hw::page_size).value() == guarded - hw::page_size);
    CHECK(native::native_munmap(r, guarded - hw::page_size, hw::page_size));
    // Mappings without an address stay out of the room it may grow into.
    r.limits.stack.current = 0x1000000;
    const uptr room = native::stack_floor(r) - native::stack_gap, lowest = hw::layout_base + 0x1000000;
    CHECK(native::first_fit(r, room - lowest) == lowest && !native::first_fit(r, room - lowest + hw::page_size));
    CHECK(fixture.map(hw::page_size, room - hw::page_size));
}

void check_first_touch_work()
{
    Fixture fixture;
    auto& r = fixture.resources;
    auto& pool = native::page_pool;
    constexpr usize step = hw::page_size, size = 16 * step;
    native::process_cost = {};
    const auto allocation = pool.allocations();
    const auto mapped = native::native_mmap(r, 0, size, 3, 0x22, ~uptr{0}, 0);
    CHECK(mapped && pool.allocations() == allocation && !native::process_cost.map_rebuilds);
    const auto address = mapped.value();
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, address + 17};
    native::ModuleFaultResult file{};
    const auto touch = [&] { return native::resolve_user_fault(r, trap, r.mm.translation_sequence.load(), &file); };
    mock::fail_update = true;
    CHECK(!touch() && !mock::page(r.native_space, address));
    CHECK(pool.reserved_count() == 16 && pool.user_count() == 2);
    mock::fail_update = false;
    native::process_cost = {};
    const auto updates = mock::updates;
    CHECK(touch() && file == native::ModuleFaultResult::none);
    const auto& cost = native::process_cost;
    CHECK(cost.fault_holds == 1 && cost.lookups == 1 && cost.zero_batches == 1 && cost.zero_bytes == size);
    CHECK(mock::changed == 16 && mock::updates == updates + 1 && !pool.reserved_count() && pool.user_count() == 18);
    for (usize i = 0; i < 16; ++i)
    {
        auto* page = mock::page(r.native_space, address + i * step);
        CHECK(page && page->flags == 3);
        const auto* bytes = reinterpret_cast<const u8*>(page->physical_address);
        for (usize j = 0; j < step; ++j)
        {
            CHECK(!bytes[j]);
        }
    }
    const auto hot = pool.allocations();
    CHECK(native::native_mprotect(r, address, size, 1));
    CHECK(!r.memory.allows_user_access(address, size, memory::page_write));
    CHECK(native::native_mprotect(r, address, size, 3));
    CHECK(!cost.initialized_records && cost.saved_records == 32);
    CHECK(r.memory.allows_user_access(address, size, memory::page_write));
    CHECK(native::native_munmap(r, address, size));
    // The retirement candidate still owns one record run and one token run.
    CHECK(!cost.map_rebuilds && pool.allocations() == hot + 2 && pool.user_count() == 2);
    CHECK(native::native_mmap(r, address, size, 3, 0x22, ~uptr{0}, 0).value() == address);
    CHECK(native::native_mprotect(r, address + step, step, 0));
    CHECK(touch() && mock::changed == 1 && pool.reserved_count() == 15);
    CHECK(!mock::page(r.native_space, address + step));
    CHECK(native::native_munmap(r, address, size));
    CHECK(!pool.reserved_count() && pool.user_count() == 2);
}

void check_alias_slots()
{
    namespace disk = native::disk;
    Fixture fixture;
    disk::File file;
    disk::Page page{&file};
    std::array<u16, disk::aliases_per_process> slots;
    auto attach = [&](usize i) { return disk::attach(page, fixture.resources, hw::user_begin + i * hw::page_size); };
    for (usize i = 0; i < slots.size(); ++i)
    {
        auto result = attach(i);
        CHECK(result);
        slots[i] = result.value();
    }
    CHECK(!attach(slots.size()) && file.aliases == slots.size());
    const auto high = disk::used_aliases;
    const auto owners = disk::used_owners;
    disk::detach(slots[7]);
    CHECK(disk::aliases[slots[6]].previous == slots[8] && disk::aliases[slots[8]].next == slots[6]);
    CHECK(disk::aliases[slots[7]].next == slots[6]);
    CHECK(attach(7).value() == slots[7] && disk::used_aliases == high);
    for (auto slot : slots)
    {
        disk::detach(slot);
    }
    CHECK(!file.aliases && !page.aliases && !disk::owner_head(&fixture.resources));
    CHECK(attach(0).value() == slots.back() && disk::used_owners == owners);
    disk::detach(slots.back());

    // Model the first store to an attached shared page, without provider I/O.
    auto& r = fixture.resources;
    const auto mapped = native::native_mmap(r, 0, hw::page_size, 3, 0x21 | posix::map_POPULATE, ~uptr{0}, 0);
    CHECK(mapped);
    const auto at = mapped.value();
    const auto index = native::record_at(r.native_pages, at);
    auto& record = r.native_pages[index];
    page.frame = *r.native_pages.frame(index);
    file.size = hw::page_size;
    record.shm = native::shm_shared;
    record.shm_slot = disk::attach(page, r, at).value();
    native::settle_access(record, 3, false);
    const auto allocations = native::page_pool.allocations();
    native::ModuleFaultResult result{};
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, at};
    native::process_cost = {};
    CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load(), &result));
    CHECK(native::process_cost.fault_holds == 1 && native::process_cost.lookups == 1);
    CHECK(page.dirty && file.dirty == &page && record.flags == 3 && !record.copy_on_write);
    CHECK(native::page_pool.allocations() == allocations && record.physical_address == page.frame.address);
    CHECK(native::native_munmap(r, at, hw::page_size));
    CHECK(!file.aliases && !page.aliases);
}

void check_demand_ranges()
{
    Fixture fixture;
    auto& r = fixture.resources;
    auto& pool = native::page_pool;
    constexpr usize count = 256, step = hw::page_size;
    const auto initial = pool.allocations();
    for (usize length : {1u, 16u, 48u})
    {
        native::process_cost = {};
        const auto pair = native::native_mmap(r, 0, length * step, 3, 0x22, ~uptr{0}, 0);
        CHECK(pair && pool.reserved_count() == length && !mock::page(r.native_space, pair.value()));
        CHECK(native::native_munmap(r, pair.value(), length * step));
        CHECK(!pool.reserved_count() && pool.allocations() == initial);
        CHECK(native::process_cost.initialized_records == length && native::process_cost.saved_records == length);
    }
    const auto cold = native::native_mmap(r, 0, 16 * step, 3, 0x22, ~uptr{0}, 0);
    CHECK(cold && pool.allocations() == initial && pool.reserved_count() == 16);
    mock::fail_update = true;
    CHECK(!native::native_munmap(r, cold.value(), 16 * step) && pool.reserved_count() == 16);
    CHECK(!native::native_mmap(r, 0, step, 3, 0x22, ~uptr{0}, 0) && pool.reserved_count() == 16);
    mock::fail_update = false;
    CHECK(native::native_munmap(r, cold.value(), 16 * step));
    CHECK(pool.allocations() == initial && !pool.reserved_count());
    const auto mapped = native::native_mmap(r, 0, count * step, 3, 0x22, ~uptr{0}, 0);
    CHECK(mapped && pool.user_count() == 2 && pool.reserved_count() == count);
    const auto base = mapped.value();
    const auto at = base + 128 * step;
    CHECK(!mock::page(r.native_space, at) && r.memory.allows_user_access(at, step, memory::page_write));
    CHECK(native::native_mprotect(r, at, step, 0));
    CHECK(mock::removed == 1 && mock::changed == 1 && pool.user_count() == 2);
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, at};
    auto touch = [&] { return native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()); };
    CHECK(!touch());
    CHECK(native::native_mprotect(r, at, step, 3));
    // Even an unrelated owner exhausting RAM cannot take deferred backing.
    static std::array<memory::PhysicalFrame, native::hosted_page_count> held;
    usize n = 0;
    while (auto frame = native::native_frames.allocate())
    {
        held[n++] = frame.value();
    }
    CHECK(n && native::native_frames.free_frames() == count && !pool.reserve_user(1));
    mock::fail_update = true;
    CHECK(!touch() && !mock::page(r.native_space, at));
    CHECK(pool.user_count() == 2 && pool.reserved_count() == count && !native::native_frames.allocate());
    mock::fail_update = false;
    CHECK(touch() && !touch());
    CHECK(!native::native_frames.allocate() && native::runtime_failure);
    while (n)
    {
        CHECK(native::native_frames.release(held[--n]));
    }
    CHECK(mock::changed == 1 && pool.user_count() == 3);
    auto* bytes = reinterpret_cast<const u8*>(mock::page(r.native_space, at)->physical_address);
    for (usize i = 0; i < step; ++i)
    {
        CHECK(!bytes[i]);
    }
    CHECK(pool.reserved_count() == count - 1);
    const auto allocated = pool.allocations();
    const auto updates = mock::updates;
    CHECK(native::native_mprotect(r, at, 16 * step, 1));
    CHECK(mock::updates == updates + 1 && mock::changed == 16 && pool.allocations() == allocated);
    mock::fail_update = true;
    CHECK(!native::native_mprotect(r, at, 16 * step, 3));
    CHECK(mock::page(r.native_space, at)->flags == 1 && !r.memory.allows_user_access(at, step, memory::page_write));
    mock::fail_update = false;
    CHECK(native::native_mprotect(r, at, 16 * step, 3) && pool.allocations() == allocated);
    CHECK(native::native_mprotect(r, at, step, 1));
    CHECK(mock::changed == 1 && mock::removed == 1 && mock::page(r.native_space, at)->flags == 1);
    CHECK(native::native_munmap(r, at, step));
    CHECK(!mock::changed && mock::removed == 1);
    CHECK(native::native_munmap(r, base, count * step));
    CHECK(!pool.reserved_count() && pool.user_count() == 2);
    CHECK(!native::native_mmap(r, 0, pool.user_capacity_count() * step, 3, 0x22, ~uptr{0}, 0));
    CHECK(!pool.reserved_count());
}

void check_transaction_rollback()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto mapped = fixture.map(4096);
    CHECK(mapped);
    const auto old_space = resources.native_space;
    const auto old_areas = resources.memory.area_count();
    const usize before = mock::used_frames();
    mock::fail_update = true;
    CHECK(!fixture.map(8192));
    CHECK(!native::native_mprotect(resources, mapped.value(), 4096, 1));
    CHECK(!native::native_munmap(resources, mapped.value(), 4096));
    mock::fail_update = false;
    CHECK(resources.native_space.root == old_space.root && resources.memory.area_count() == old_areas);
    CHECK(mock::used_frames() == before && mock::live_spaces() == 1);
    CHECK(mock::page(resources.native_space, mapped.value())->flags == 3);
    CHECK(native::native_mprotect(resources, mapped.value(), 4096, 1));
}

void check_backend_and_metadata_limits()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    std::array<hw::AddressSpace, mock::slot_count - 1> borrowed{};
    for (auto& space : borrowed)
    {
        auto created = native::create_page_space(resources.native_pages);
        CHECK(created);
        space = created.value();
    }
    // Every address-space slot is taken; a mapping change needs none.
    const auto mapped = fixture.map(4096);
    CHECK(mapped && mock::live_spaces() == mock::slot_count);
    CHECK(native::native_munmap(resources, mapped.value(), 4096) && mock::used_frames() == 2);
    for (auto& space : borrowed)
    {
        CHECK(hw::destroy_space(space));
    }
    // The model has fewer frames than a process may have areas: the areas
    // past the fixture's stand in the map alone.
    for (usize i = 0; i < sched::max_memory_areas - 2; ++i)
    {
        CHECK(resources.memory.add_area(
            {hw::user_begin + 0x2000000 + i * 8192, 4096, memory::page_read | memory::page_user}
        ));
    }
    CHECK(resources.memory.area_count() == sched::max_memory_areas);
    const auto previous = resources.native_space;
    const auto count = mock::used_frames();
    CHECK(fixture.map(4096, hw::user_begin + 0x4000000).status().code() == StatusCode::no_memory);
    CHECK(mock::used_frames() == count && mock::live_spaces() == 1);
    CHECK(resources.native_space.root == previous.root && resources.native_space.generation == previous.generation);
    CHECK(resources.memory.area_count() == sched::max_memory_areas);
    CHECK(native::page_memory_map(resources.native_pages, resources.memory = sched::MemoryMap{&native::page_pool}));
    CHECK(fixture.map(4096, hw::user_begin + 0x4000000) && resources.memory.area_count() == 3);
}

void check_pool_failure_rolls_back_partial_allocation()
{
    Fixture fixture;
    native::Pages borrowed[8];
    for (usize count = 0; count < native::page_pool.user_capacity_count() - 3; ++count)
    {
        CHECK(native::allocate(borrowed[count / 128], hw::user_begin + (count % 128) * 4096, 3));
    }
    CHECK(mock::used_frames() == native::page_pool.user_capacity_count() - 1);
    CHECK(fixture.map(8192).status().code() == StatusCode::no_memory);
    CHECK(
        mock::used_frames() == native::page_pool.user_capacity_count() - 1 && fixture.resources.native_pages.size() == 2
    );
    for (auto& pages : borrowed)
    {
        hw::AddressSpace empty;
        native::release(empty, pages);
    }
    CHECK(mock::used_frames() == 2);
}

void check_fixed_replacement()
{
    Fixture fixture;
    auto& r = fixture.resources;
    const uptr start = hw::user_begin + 0x10000;
    CHECK(fixture.map(3 * hw::page_size, start));
    auto* first = reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address);
    first[0] = 0x65;
    const usize before = mock::used_frames();
    const auto previous = r.native_space;
    mock::fail_update = true;
    CHECK(!native::native_mmap(r, start, 2 * hw::page_size, 0, 0x32 | posix::map_POPULATE, ~uptr{0}, 0));
    CHECK(mock::used_frames() == before && first[0] == 0x65);
    CHECK(r.native_space.root == previous.root && r.native_space.generation == previous.generation);
    mock::fail_update = false;
    auto replaced = native::native_mmap(r, start, 2 * hw::page_size, 0, 0x32 | posix::map_POPULATE, ~uptr{0}, 0);
    CHECK(replaced && replaced.value() == start && mock::used_frames() == before);
    CHECK(!mock::page(r.native_space, start) && !mock::page(r.native_space, start + hw::page_size));
    CHECK(mock::page(r.native_space, start + 2 * hw::page_size));
    CHECK(native::native_mprotect(r, start, hw::page_size, 3));
    CHECK(*reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address) == 0);
    // Replacement can also cover holes and must respect the final page count.
    CHECK(native::native_mmap(r, start - hw::page_size, 5 * hw::page_size, 3, 0x32 | posix::map_POPULATE, ~uptr{0}, 0));
    CHECK(mock::used_frames() == before + 2);
}

void check_program_break()
{
    Fixture fixture;
    auto& r = fixture.resources;
    const uptr start = hw::user_begin + 0x2000;
    r.program_break_base = r.program_break = start;
    r.program_break_limit = start + 32 * hw::page_size;
    CHECK(native::native_brk(r, 0).value() == start);
    CHECK(!native::native_brk(r, start - 1));
    CHECK(!native::native_brk(r, r.program_break_limit + 1));
    CHECK(native::native_brk(r, start + hw::page_size + 1));
    CHECK(r.program_break == start + hw::page_size + 1 && mock::used_frames() == 2);
    const hw::Trap first_touch{hw::TrapKind::page_fault, 0, 0, start};
    CHECK(native::resolve_user_fault(r, first_touch, r.mm.translation_sequence.load()) && mock::used_frames() == 4);
    auto* first = reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address);
    first[0] = 0x79;
    const auto previous = r.native_space;
    CHECK(native::native_brk(r, start + hw::page_size + 2));
    CHECK(r.native_space.root == previous.root && r.native_space.generation == previous.generation);
    mock::fail_update = true;
    CHECK(!native::native_brk(r, start + 4 * hw::page_size));
    CHECK(!native::native_brk(r, start));
    CHECK(r.program_break == start + hw::page_size + 2 && mock::used_frames() == 4 && first[0] == 0x79);
    mock::fail_update = false;
    CHECK(fixture.map(hw::page_size, start + 3 * hw::page_size));
    CHECK(!native::native_brk(r, start + 4 * hw::page_size));
    CHECK(r.program_break == start + hw::page_size + 2 && first[0] == 0x79);
    CHECK(native::native_brk(r, start + 1));
    CHECK(mock::used_frames() == 4 && first[0] == 0x79);
    CHECK(native::native_brk(r, start));
    CHECK(mock::used_frames() == 3);
    CHECK(native::native_brk(r, start + 1));
    CHECK(native::resolve_user_fault(r, first_touch, r.mm.translation_sequence.load()));
    CHECK(*reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address) == 0);
}

void review_fixed_full_process_capacity()
{
    Fixture f;
    auto& r = f.resources;
    const uptr start = hw::user_begin + 0x10000;
    CHECK(f.map(126 * hw::page_size, start));
    CHECK(r.native_pages.size() == 128 && mock::used_frames() == 128);
    auto* untouched =
        reinterpret_cast<unsigned char*>(mock::page(r.native_space, start + 2 * hw::page_size)->physical_address);
    untouched[0] = 73;
    auto replaced = native::native_mmap(r, start, 2 * hw::page_size, 3, 0x32 | posix::map_POPULATE, ~uptr{0}, 0);
    CHECK(replaced && replaced.value() == start);
    CHECK(r.native_pages.size() == 128 && mock::used_frames() == 128 && untouched[0] == 73);
    CHECK(*reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address) == 0);
}

void review_fixed_pool_failure_rollback()
{
    Fixture f;
    auto& r = f.resources;
    const uptr start = hw::user_begin + 0x10000;
    CHECK(f.map(3 * hw::page_size, start));
    auto* old = reinterpret_cast<unsigned char*>(mock::page(r.native_space, start)->physical_address);
    old[0] = 91;
    const auto previous = r.native_space;
    native::Pages borrowed[8];
    const usize count = native::page_pool.user_capacity_count() - mock::used_frames() - 1;
    for (usize i = 0; i < count; ++i)
    {
        CHECK(native::allocate(borrowed[i / 128], hw::user_begin + (i % 128) * hw::page_size, 3));
    }
    CHECK(mock::used_frames() == native::page_pool.user_capacity_count() - 1);
    CHECK(!native::native_mmap(r, start, 2 * hw::page_size, 0, 0x32, ~uptr{0}, 0));
    CHECK(mock::used_frames() == native::page_pool.user_capacity_count() - 1 && old[0] == 91);
    CHECK(r.native_space.root == previous.root && r.native_space.generation == previous.generation);
    CHECK(mock::page(r.native_space, start)->flags == 3);
    for (auto& pages : borrowed)
    {
        hw::AddressSpace empty;
        native::release(empty, pages);
    }
    CHECK(mock::used_frames() == 5);
}

void review_brk_prot_none_collision()
{
    Fixture f;
    auto& r = f.resources;
    const uptr start = hw::user_begin + 0x2000;
    r.program_break_base = r.program_break = start;
    r.program_break_limit = start + 16 * hw::page_size;
    CHECK(native::native_brk(r, start + 1));
    const auto blocked = f.map(hw::page_size, start + 2 * hw::page_size, 0);
    CHECK(blocked && blocked.value() == start + 2 * hw::page_size);
    const auto old_space = r.native_space;
    CHECK(!native::native_brk(r, start + 3 * hw::page_size));
    CHECK(r.program_break == start + 1 && mock::used_frames() == 3);
    CHECK(r.native_space.root == old_space.root && r.native_space.generation == old_space.generation);
    CHECK(native::native_munmap(r, blocked.value(), hw::page_size));
    CHECK(native::native_brk(r, start + 3 * hw::page_size));
    CHECK(r.program_break == start + 3 * hw::page_size && mock::used_frames() == 2);
    hw::Trap touch{hw::TrapKind::page_fault, 0, 0, start};
    CHECK(native::resolve_user_fault(r, touch, r.mm.translation_sequence.load()) && mock::used_frames() == 5);
    auto* tail =
        reinterpret_cast<unsigned char*>(mock::page(r.native_space, start + 2 * hw::page_size)->physical_address);
    tail[0] = 99;
    CHECK(native::native_brk(r, start + 1));
    CHECK(mock::used_frames() == 3);
    CHECK(native::native_brk(r, start + 3 * hw::page_size));
    touch.fault_address = start + 2 * hw::page_size;
    CHECK(native::resolve_user_fault(r, touch, r.mm.translation_sequence.load()));
    CHECK(
        *reinterpret_cast<unsigned char*>(mock::page(r.native_space, start + 2 * hw::page_size)->physical_address) == 0
    );
}

void check_mapping_changes_keep_the_space()
{
    Fixture fixture;
    auto& r = fixture.resources;
    const auto original = r.native_space;
    const auto count = mock::used_frames();
    const auto updates = mock::updates;
    // No mapping call builds an address space or retires one.
    mock::fail_create = mock::fail_all_retirement = true;
    const auto first = fixture.map(3 * hw::page_size);
    CHECK(first && mock::used_frames() == count + 3 && mock::updates == updates + 1);
    CHECK(native::native_mprotect(r, first.value(), hw::page_size, 0));
    CHECK(!mock::page(original, first.value()) && mock::page(original, first.value() + hw::page_size));
    CHECK(native::native_mprotect(r, first.value(), hw::page_size, 3));
    CHECK(native::native_munmap(r, first.value() + hw::page_size, hw::page_size));
    CHECK(mock::used_frames() == count + 2 && mock::updates == updates + 4);
    // First fit: the hole is found again, a larger range goes above it.
    CHECK(fixture.map(hw::page_size).value() == first.value() + hw::page_size);
    CHECK(fixture.map(2 * hw::page_size).value() == first.value() + 3 * hw::page_size);
    const auto moved = native::native_mremap(r, first.value(), hw::page_size, 2 * hw::page_size, true);
    CHECK(moved && moved.value() == first.value() + 5 * hw::page_size && !mock::page(original, first.value()));
    // A hint whose range ends where a page begins is free.
    CHECK(fixture.map(hw::page_size, first.value()).value() == first.value());
    CHECK(native::native_munmap(r, first.value(), 7 * hw::page_size));
    // A thread that read a page while it was replaced repeats the access; the
    // same fault after the change is genuine.
    CHECK(fixture.map(hw::page_size, first.value()));
    hw::Trap trap{};
    trap.kind = hw::TrapKind::page_fault;
    trap.fault_address = first.value();
    const auto before = r.mm.translation_sequence.load();
    CHECK(native::native_mmap(r, first.value(), hw::page_size, 1, 0x32, ~uptr{0}, 0));
    CHECK(native::resolve_user_fault(r, trap, before));
    CHECK(!native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
    CHECK(native::native_munmap(r, first.value(), hw::page_size));
    mock::fail_create = mock::fail_all_retirement = false;
    CHECK(native::same_space(r.native_space, original) && mock::live_spaces() == 1);
    CHECK(r.native_pages.size() == 2 && mock::used_frames() == count && native::page_pool.pinned_count() == 0);
}

void check_noop_unmap_with_exhausted_metadata_quota()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    const auto original = resources.native_space;
    auto* stack =
        reinterpret_cast<unsigned char*>(mock::page(original, hw::user_end - hw::page_size)->physical_address);
    stack[0] = 0x7b;
    std::array<native::NativePagePool::Lease, native::kernel_reserve_pages> held{};
    usize count = 0;
    for (;;)
    {
        auto lease = native::page_pool.allocate_kernel_page();
        if (!lease)
        {
            CHECK(lease.status().code() == StatusCode::no_memory);
            break;
        }
        CHECK(count < held.size());
        held[count++] = std::move(lease.value());
    }
    CHECK(count && native::page_pool.object_count() == native::page_pool.kernel_reserve_count());
    const auto allocations = native::page_pool.allocations();
    const auto releases = native::page_pool.releases();
    const auto users = native::page_pool.user_count();
    const auto areas = resources.memory.area_count();
    mock::fail_update = true;
    CHECK(native::native_munmap(resources, hw::user_begin + 0x4000000, hw::page_size));
    mock::fail_update = false;
    CHECK(resources.native_space.root == original.root && resources.native_space.generation == original.generation);
    CHECK(resources.native_pages.size() == 2 && resources.memory.area_count() == areas);
    CHECK(native::page_pool.allocations() == allocations && native::page_pool.releases() == releases);
    CHECK(native::page_pool.user_count() == users && mock::live_spaces() == 1 && stack[0] == 0x7b);
    while (count)
    {
        CHECK(native::page_pool.release_kernel_page(held[--count]));
    }
}

void check_munmap_failure_is_atomic_at_metadata_quota()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto mapped = fixture.map(hw::page_size);
    CHECK(mapped);
    const auto original = resources.native_space;
    auto* bytes = reinterpret_cast<unsigned char*>(mock::page(original, mapped.value())->physical_address);
    bytes[0] = 0x6d;
    std::array<native::NativePagePool::Lease, native::kernel_reserve_pages> held{};
    usize count = 0;
    for (;;)
    {
        auto lease = native::page_pool.allocate_kernel_page();
        if (!lease)
        {
            CHECK(lease.status().code() == StatusCode::no_memory);
            break;
        }
        CHECK(count < held.size());
        held[count++] = std::move(lease.value());
    }
    const auto users = native::page_pool.user_count();
    const auto areas = resources.memory.area_count();
    CHECK(native::native_munmap(resources, mapped.value(), hw::page_size).code() == StatusCode::no_memory);
    CHECK(resources.native_space.root == original.root && resources.native_space.generation == original.generation);
    CHECK(resources.native_pages.size() == 3 && resources.memory.area_count() == areas);
    CHECK(native::page_pool.user_count() == users && mock::live_spaces() == 1 && bytes[0] == 0x6d);
    CHECK(mock::page(resources.native_space, mapped.value())->physical_address == reinterpret_cast<uptr>(bytes));
    CHECK(count >= 2);
    // A native candidate now leases both mapping records and exact tokens.
    CHECK(native::page_pool.release_kernel_page(held[--count]));
    CHECK(native::page_pool.release_kernel_page(held[--count]));
    CHECK(native::native_munmap(resources, mapped.value(), hw::page_size));
    CHECK(resources.native_pages.size() == 2 && native::page_pool.user_count() == users - 1);
    CHECK(mock::page(resources.native_space, mapped.value()) == nullptr);
    while (count)
    {
        CHECK(native::page_pool.release_kernel_page(held[--count]));
    }
}

void check_complete_runtime_purpose_budget()
{
    CHECK(native::activate_pool());
    CHECK(native::page_pool.used_count() == 0);
    // Mapping metadata and translation tables share whatever part of the
    // reserve the runtime objects leave; one directory can take all of it.
    const usize metadata_pages = native::kernel_reserve_pages - native::kernel_object_pages;
    std::array<native::Pages, 1> directories;
    CHECK(directories[0].reserve(native::page_pool, metadata_pages * hw::page_size / native::Pages::record_bytes));
    CHECK(directories[0].record_pages() == metadata_pages && directories[0].frame_pages() == 0);
    CHECK(native::page_pool.object_count() == metadata_pages);
    std::array<native::NativePagePool::Lease, native::kernel_object_pages> objects;
    for (auto& object : objects)
    {
        auto acquired = native::page_pool.allocate_kernel_page();
        CHECK(acquired);
        object = std::move(acquired.value());
    }
    CHECK(native::page_pool.object_count() == native::kernel_reserve_pages);
    std::array<uptr, native::hosted_page_count> users{};
    const usize user_limit = native::page_pool.user_capacity_count();
    for (usize i = 0; i < user_limit; ++i)
    {
        auto acquired = native::page_pool.allocate();
        CHECK(acquired);
        users[i] = acquired.value();
    }
    CHECK(native::page_pool.free_count() == 0);
    CHECK(native::page_pool.allocate().status().code() == StatusCode::no_memory);
    CHECK(native::page_pool.allocate_kernel_page().status().code() == StatusCode::no_memory);
    CHECK(native::page_pool.user_count() == user_limit);
    CHECK(native::page_pool.object_count() == native::kernel_reserve_pages);
    for (usize i = 0; i < user_limit; ++i)
    {
        CHECK(native::page_pool.release(users[i]));
    }
    for (auto& object : objects)
    {
        CHECK(native::page_pool.release_kernel_page(object));
    }
    for (auto& directory : directories)
    {
        CHECK(directory.clear());
    }
    CHECK(native::page_pool.used_count() == 0 && native::page_pool.free_count() == native::page_pool.total_count());
    CHECK(native::page_pool.quarantined_kernel_page_count() == 0);
}

void check_over_quota_mapping_publication()
{
    // Preserve the original token-less directory as an explicit early refusal;
    // valid alias publication beyond the data-page quota is tested separately.
    Fixture fixture;
    native::Pages aliases;
    const usize count = native::page_pool.user_capacity_count() + 1;
    CHECK(count <= native::Pages::capacity);
    CHECK(aliases.reserve(native::page_pool, count));
    const uptr frame = fixture.resources.native_pages[0].physical_address;
    for (usize i = 0; i < count; ++i)
    {
        CHECK(aliases.push_back({hw::user_begin + i * hw::page_size, frame, hw::page_read}));
    }
    const usize spaces = mock::live_spaces();
    CHECK(native::create_page_space(aliases).status().code() == StatusCode::fault);
    CHECK(mock::live_spaces() == spaces && native::page_pool.user_count() == 2);
    CHECK(aliases.clear());
}

void check_exact_alias_publication_above_data_page_quota()
{
    Fixture fixture;
    // The file table and page index are object runs that leave with the file.
    const auto initial_objects = native::page_pool.object_count();
    CHECK(native::shared_files.bind(native::page_pool));
    auto reservation = native::shared_files.reserve("exact alias capacity");
    CHECK(reservation);
    auto published = reservation.value().publish();
    CHECK(published);
    const auto file = published.value();
    CHECK(native::shared_files.initialize_size(file, hw::page_size));
    CHECK(native::shared_files.add_seals(file, 6));
    const auto frame = native::shared_files.page(file, 0).value();
    const usize count = native::page_pool.user_capacity_count() + 1;
    CHECK(count <= native::Pages::capacity && count > native::page_pool.user_capacity_count());
    const auto baseline_users = native::page_pool.user_count();
    const auto baseline_objects = native::page_pool.object_count();
    const auto baseline_spaces = mock::live_spaces();
    native::Pages aliases;
    CHECK(aliases.reserve(native::page_pool, count, true));
    const auto allocations = native::page_pool.allocations();
    for (usize index = 0; index < count; ++index)
    {
        CHECK(native::shared_files.retain_alias(frame));
        CHECK(aliases.push_back({hw::user_begin + index * hw::page_size, frame.address, hw::page_read}, frame));
    }
    CHECK(native::shared_files.ledger().aliases == count);
    CHECK(native::page_pool.reference_count(frame.address) == count + 1);
    CHECK(native::page_pool.user_count() == baseline_users && native::page_pool.allocations() == allocations);
    // The separate mapping record bound refuses before acquiring any new data
    // ownership or disturbing the already reserved exact-token directory.
    const auto metadata = native::page_pool.object_count();
    CHECK(aliases.reserve(native::page_pool, native::Pages::capacity + 1, true).code() == StatusCode::no_memory);
    CHECK(aliases.size() == count && native::page_pool.object_count() == metadata);
    CHECK(native::shared_files.ledger().aliases == count);
    mock::fail_create = true;
    CHECK(native::create_page_space(aliases).status().code() == StatusCode::no_memory);
    mock::fail_create = false;
    CHECK(mock::live_spaces() == baseline_spaces && native::page_pool.reference_count(frame.address) == count + 1);
    auto created = native::create_page_space(aliases);
    CHECK(created && mock::live_spaces() == baseline_spaces + 1);
    auto space = created.value();
    CHECK(mock::page(space, hw::user_begin)->physical_address == frame.address);
    CHECK(mock::page(space, hw::user_begin + (count - 1) * hw::page_size)->physical_address == frame.address);
    CHECK(native::shared_files.release_description(file));
    CHECK(
        !native::shared_files.info(file).value().description && native::shared_files.info(file).value().aliases == count
    );
    native::release(space, aliases);
    CHECK(!space.root && aliases.empty() && mock::live_spaces() == baseline_spaces);
    const auto ledger = native::shared_files.ledger();
    CHECK(
        !ledger.files && !ledger.aliases && !ledger.retiring_files && !ledger.retained_frames && !ledger.reserved_cells
    );
    CHECK(!native::page_pool.valid(frame) && native::page_pool.user_count() == baseline_users - 1);
    CHECK(native::page_pool.object_count() == initial_objects && baseline_objects > initial_objects);
}

void check_shared_pressure_with_live_image_footprint()
{
    {
        Fixture fixture;
        // Match the genuine shell plus POSIX image footprint, without claiming
        // that these hosted backing frames execute an ELF or isolate a process.
        std::array<uptr, 74> image_frames{};
        for (auto& frame : image_frames)
        {
            auto acquired = native::page_pool.allocate();
            CHECK(acquired);
            frame = acquired.value();
        }
        CHECK(native::page_pool.user_count() == 76);
        auto shared_map = [&](usize pages)
        {
            return native::native_mmap(
                fixture.resources,
                0,
                pages * hw::page_size,
                3,
                posix::map_SHARED | posix::map_ANONYMOUS | posix::map_POPULATE,
                ~uptr{0},
                0
            );
        };
        const usize mapping_pages = (native::page_pool.user_capacity_count() - 76) / 2;
        CHECK(mapping_pages > 1);
        auto first = shared_map(mapping_pages);
        CHECK(first);
        auto* first_bytes = reinterpret_cast<unsigned char*>(
            mock::page(fixture.resources.native_space, first.value())->physical_address
        );
        auto* last_bytes = reinterpret_cast<unsigned char*>(
            mock::page(fixture.resources.native_space, first.value() + (mapping_pages - 1) * hw::page_size)
                ->physical_address
        );
        first_bytes[0] = 61;
        last_bytes[0] = 62;
        auto second = shared_map(mapping_pages);
        CHECK(second);
        auto* second_bytes = reinterpret_cast<unsigned char*>(
            mock::page(fixture.resources.native_space, second.value())->physical_address
        );
        second_bytes[0] = 63;
        const usize occupied = 76 + 2 * mapping_pages;
        CHECK(native::page_pool.user_count() == occupied);
        const auto original = fixture.resources.native_space;
        const usize objects = native::page_pool.object_count();
        const usize records = fixture.resources.native_pages.size();
        CHECK(
            shared_map(native::page_pool.user_capacity_count() - occupied + 1).status().code() == StatusCode::no_memory
        );
        CHECK(
            fixture.resources.native_space.root == original.root
            && fixture.resources.native_space.generation == original.generation
        );
        CHECK(native::page_pool.user_count() == occupied && native::page_pool.object_count() == objects);
        CHECK(fixture.resources.native_pages.size() == records && mock::live_spaces() == 1);
        CHECK(first_bytes[0] == 61 && last_bytes[0] == 62 && second_bytes[0] == 63);
        CHECK(native::page_pool.pinned_count() == 0 && native::page_pool.pending_count() == 0);
        CHECK(native::native_munmap(fixture.resources, second.value(), mapping_pages * hw::page_size));
        CHECK(native::native_munmap(fixture.resources, first.value(), mapping_pages * hw::page_size));
        CHECK(native::page_pool.user_count() == 76);
        for (uptr frame : image_frames)
        {
            CHECK(native::page_pool.release(frame));
        }
    }
    CHECK(native::page_pool.used_count() == 0 && mock::live_spaces() == 0);
    CHECK(native::page_pool.quarantined_kernel_page_count() == 0);
}

native::SharedFileHandle shared_file()
{
    CHECK(native::shared_files.bind(native::page_pool));
    auto reserved = native::shared_files.reserve("quarantine English buffer");
    CHECK(reserved);
    auto published = reserved.value().publish();
    CHECK(published);
    CHECK(native::shared_files.initialize_size(published.value(), hw::page_size));
    CHECK(native::shared_files.add_seals(published.value(), 6));
    return published.value();
}

native::QuarantinedSpace* quarantine_for(const hw::AddressSpace& space)
{
    for (auto& saved : native::quarantined_spaces)
    {
        if (saved.used && native::same_space(saved.space, space))
        {
            return &saved;
        }
    }
    return nullptr;
}

static_assert(!std::is_copy_constructible_v<native::Image> && !std::is_copy_assignable_v<native::Image>);
static_assert(
    !std::is_copy_constructible_v<native::ImageRetirementReservation>
    && !std::is_move_assignable_v<native::ImageRetirementReservation>
);

native::Image modeled_image()
{
    auto reserved = native::ImageRetirementReservation::reserve();
    CHECK(reserved);
    native::Image image{std::move(reserved.value())};
    CHECK(native::allocate(image.pages, hw::user_begin + 4 * hw::page_size, hw::page_read | hw::page_execute));
    CHECK(native::allocate(image.pages, hw::user_begin + 5 * hw::page_size, hw::page_read | hw::page_write));
    const auto created = native::create_page_space(image.pages);
    CHECK(created);
    image.space = created.value();
    return image;
}

void finish_retained_image(hw::AddressSpace identity)
{
    native::Pages empty;
    CHECK(native::retire_space(identity, empty));
    CHECK(!identity.root);
}

void check_image_owner_move_and_destructor()
{
    Fixture fixture;
    const auto users = native::page_pool.user_count();
    const auto objects = native::page_pool.object_count();
    {
        auto source = modeled_image();
        const auto identity = source.space;
        const auto frame = *source.pages.frame(0);
        native::Image moved{std::move(source)};
        CHECK(!source.retirement.active() && !source.space.root && source.pages.empty());
        CHECK(native::same_space(moved.space, identity) && native::page_pool.valid(frame));
        CHECK(mock::live_spaces() == 2 && native::page_pool.user_count() == users + 2);
    }
    CHECK(mock::live_spaces() == 1 && native::page_pool.user_count() == users);
    CHECK(native::page_pool.object_count() == objects);
    for (const auto& saved : native::quarantined_spaces)
    {
        CHECK(!saved.used && !saved.reserved);
    }
}

void check_exec_failed_old_retirement_skips_install()
{
    Fixture fixture;
    auto old = native::ImageRetirementReservation::reserve();
    CHECK(old);
    auto image = modeled_image();
    const auto previous = fixture.resources.native_space;
    const auto replacement_frame = *image.pages.frame(0);
    mock::fail_destroy_root = previous.root;
    usize calls{};
    CHECK(
        native::retire_then_install(
            fixture.resources,
            image,
            old.value(),
            [&]
            {
                ++calls;
                return Status::success();
            }
        ).code()
        == StatusCode::busy
    );
    CHECK(!calls && !fixture.resources.native_space.root && fixture.resources.native_pages.empty());
    CHECK(!image.retirement.active() && !image.space.root && image.pages.empty());
    CHECK(!native::page_pool.valid(replacement_frame));
    auto* saved = quarantine_for(previous);
    CHECK(saved && saved->pages.size() == 2 && saved->pin_complete && !saved->table_retired);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::discharged);
        CHECK(saved->pin_held(index) && native::page_pool.valid(*saved->pages.frame(index)));
        CHECK(native::page_pool.reference_count(saved->pages[index].physical_address) == 0);
    }
    CHECK(mock::live_spaces() == 1 && native::page_pool.user_count() == 2);
    mock::fail_destroy_root = 0;
    finish_retained_image(previous);
    CHECK(!saved->used && !native::page_pool.used_count() && !mock::live_spaces());
    native::runtime_failure = {};
}

void check_exec_failed_install_retains_replacement()
{
    Fixture fixture;
    auto old = native::ImageRetirementReservation::reserve();
    CHECK(old);
    auto image = modeled_image();
    const auto replacement = image.space;
    const auto frame = *image.pages.frame(0);
    mock::fail_destroy_root = replacement.root;
    usize calls{};
    CHECK(
        native::retire_then_install(
            fixture.resources,
            image,
            old.value(),
            [&]
            {
                ++calls;
                CHECK(!fixture.resources.native_space.root && fixture.resources.native_pages.empty());
                CHECK(image.pages.frame(0)->generation == frame.generation);
                return Status::io_error("injected install preparation refusal");
            }
        ).code()
        == StatusCode::io_error
    );
    CHECK(calls == 1 && native::runtime_failure.code() == StatusCode::io_error);
    auto* saved = quarantine_for(replacement);
    CHECK(
        saved && saved->pages.frame(0)->generation == frame.generation && saved->pages.frame(0)->owner == frame.owner
    );
    CHECK(saved->pin_complete && saved->pin_held(0) && native::page_pool.valid(frame));
    CHECK(!image.retirement.active() && image.pages.empty() && !image.space.root);
    CHECK(mock::live_spaces() == 1 && native::page_pool.user_count() == 2);
    mock::fail_destroy_root = 0;
    finish_retained_image(replacement);
    CHECK(!saved->used && !native::page_pool.used_count() && !mock::live_spaces());
    native::runtime_failure = {};
}

void check_exec_failed_old_shared_aliases_retire_once()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    CHECK(
        native::
            native_mmap(fixture.resources, 0, hw::page_size, 3, posix::map_SHARED, 3, 0, nullptr, hw::page_size, file)
    );
    CHECK(
        native::
            native_mmap(fixture.resources, 0, hw::page_size, 3, posix::map_SHARED, 3, 0, nullptr, hw::page_size, file)
    );
    CHECK(native::shared_files.release_description(file));
    CHECK(native::shared_files.ledger().files == 1 && native::shared_files.ledger().aliases == 2);
    auto previous = native::ImageRetirementReservation::reserve();
    CHECK(previous);
    auto replacement = modeled_image();
    const auto identity = fixture.resources.native_space;
    mock::fail_destroy_root = identity.root;
    usize calls{};
    CHECK(!native::retire_then_install(
        fixture.resources,
        replacement,
        previous.value(),
        [&]
        {
            ++calls;
            return Status::success();
        }
    ));
    CHECK(!calls && !native::shared_files.ledger().files && !native::shared_files.ledger().aliases);
    auto* saved = quarantine_for(identity);
    CHECK(saved && saved->pages.size() == 4 && saved->pinned_count == 4);
    usize aliases{};
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        if (saved->pages[index].physical_address == frame.address)
        {
            ++aliases;
            CHECK(saved->pages.frame(index)->generation == frame.generation && saved->pin_held(index));
            CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::discharged);
        }
    }
    CHECK(aliases == 2 && native::page_pool.valid(frame) && native::page_pool.reference_count(frame.address) == 0);
    CHECK(native::page_pool.pending_count() == 3 && mock::live_spaces() == 1);
    mock::fail_destroy_root = 0;
    finish_retained_image(identity);
    const auto ledger = native::shared_files.ledger();
    CHECK(
        !ledger.files && !ledger.aliases && !ledger.retiring_files && !ledger.retained_frames && !ledger.reserved_cells
    );
    CHECK(!native::page_pool.valid(frame) && !native::page_pool.used_count() && !mock::live_spaces());
    native::runtime_failure = {};
}

void check_exec_both_failed_tables_keep_distinct_tokens()
{
    Fixture fixture;
    auto old = native::ImageRetirementReservation::reserve();
    CHECK(old);
    auto image = modeled_image();
    const auto previous = fixture.resources.native_space;
    const auto replacement = image.space;
    const auto previous_frame = *fixture.resources.native_pages.frame(0);
    const auto replacement_frame = *image.pages.frame(0);
    mock::fail_all_retirement = true;
    usize calls{};
    CHECK(!native::retire_then_install(
        fixture.resources,
        image,
        old.value(),
        [&]
        {
            ++calls;
            return Status::success();
        }
    ));
    CHECK(!calls && mock::live_spaces() == 2);
    auto *first = quarantine_for(previous), *second = quarantine_for(replacement);
    CHECK(first && second && first != second && first->pages.size() == 2 && second->pages.size() == 2);
    CHECK(
        first->pages.frame(0)->address == previous_frame.address
        && first->pages.frame(0)->generation == previous_frame.generation
    );
    CHECK(
        second->pages.frame(0)->address == replacement_frame.address
        && second->pages.frame(0)->generation == replacement_frame.generation
    );
    CHECK(native::page_pool.pinned_count() == 4 && native::page_pool.pending_count() == 4);
    mock::fail_all_retirement = false;
    finish_retained_image(previous);
    finish_retained_image(replacement);
    CHECK(!native::page_pool.used_count() && !mock::live_spaces());
    native::runtime_failure = {};
}

void check_image_partial_pin_failure_keeps_pending_owners()
{
    Fixture fixture;
    const auto users = native::page_pool.user_count();
    auto image = modeled_image();
    const auto identity = image.space;
    const auto blocked = *image.pages.frame(1);
    for (usize count = 0; count < 65535; ++count)
    {
        CHECK(native::page_pool.pin(blocked));
    }
    mock::fail_destroy_root = identity.root;
    CHECK(image.retire().code() == StatusCode::fault);
    auto* saved = quarantine_for(identity);
    CHECK(saved && !saved->pin_complete && saved->pinned_count == 1 && saved->pin_held(0) && !saved->pin_held(1));
    CHECK(saved->pages.frame(1)->generation == blocked.generation && mock::live_spaces() == 2);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::pending);
        CHECK(native::page_pool.reference_count(saved->pages[index].physical_address) == 1);
    }
    CHECK(native::page_pool.user_count() == users + 2);
    for (usize count = 0; count < 65535; ++count)
    {
        CHECK(native::page_pool.unpin(blocked));
    }
    mock::fail_destroy_root = 0;
    finish_retained_image(identity);
    CHECK(!saved->used && native::page_pool.user_count() == users && native::page_pool.pinned_count() == 0);
    native::runtime_failure = {};
}

void check_image_failed_owner_release_retries_once()
{
    Fixture fixture;
    const auto users = native::page_pool.user_count();
    auto image = modeled_image();
    const auto first = *image.pages.frame(0), second = *image.pages.frame(1);
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, first, 1);
    CHECK(!image.retire());
    native::QuarantinedSpace* saved{};
    for (auto& row : native::quarantined_spaces)
    {
        if (row.used && row.table_retired)
        {
            saved = &row;
        }
    }
    CHECK(saved && saved->pages.frame(0)->generation == first.generation);
    CHECK(
        saved->ownership(0) == native::QuarantinedSpace::Ownership::pending
        && saved->ownership(1) == native::QuarantinedSpace::Ownership::discharged
    );
    CHECK(native::page_pool.valid(first) && !native::page_pool.valid(second));
    CHECK(native::page_pool.user_count() == users + 1 && mock::live_spaces() == 1);
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, {}, 0);
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && !native::page_pool.valid(first) && native::page_pool.user_count() == users);
    native::runtime_failure = {};
}

void check_image_retirement_capacity_preflight()
{
    Fixture fixture;
    const auto previous = fixture.resources.native_space;
    const auto users = native::page_pool.user_count(), objects = native::page_pool.object_count();
    const auto allocations = native::page_pool.allocations();
    std::array<std::optional<native::ImageRetirementReservation>, native::quarantined_spaces.size()> held;
    for (auto& slot : held)
    {
        auto reserved = native::ImageRetirementReservation::reserve();
        CHECK(reserved);
        slot.emplace(std::move(reserved.value()));
    }
    CHECK(native::ImageRetirementReservation::reserve().status().code() == StatusCode::no_memory);
    CHECK(native::same_space(fixture.resources.native_space, previous) && fixture.resources.native_pages.size() == 2);
    CHECK(
        native::page_pool.user_count() == users && native::page_pool.object_count() == objects
        && native::page_pool.allocations() == allocations && mock::live_spaces() == 1
    );
    for (auto& slot : held)
    {
        slot.reset();
    }
    // Metadata quota exhaustion is independent of reservation capacity. The
    // reservation succeeds, but staging refuses and returns its acquired frame.
    std::array<native::NativePagePool::Lease, native::kernel_reserve_pages> metadata;
    usize acquired{};
    for (;;)
    {
        auto lease = native::page_pool.allocate_kernel_page();
        if (!lease)
        {
            break;
        }
        metadata[acquired++] = std::move(lease.value());
    }
    {
        auto owner = native::ImageRetirementReservation::reserve();
        CHECK(owner);
        native::Image image{std::move(owner.value())};
        CHECK(!native::allocate(image.pages, hw::user_begin + 8 * hw::page_size, hw::page_read));
        CHECK(image.pages.empty() && native::page_pool.user_count() == users);
    }
    while (acquired)
    {
        CHECK(native::page_pool.release_kernel_page(metadata[--acquired]));
    }
    CHECK(native::page_pool.object_count() == objects && native::page_pool.user_count() == users);
    for (const auto& saved : native::quarantined_spaces)
    {
        CHECK(!saved.used && !saved.reserved);
    }
}

void check_repeated_teardown_discharges_shared_alias_once()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    auto mapped = native::native_mmap(
        fixture.resources,
        0,
        hw::page_size,
        3,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(mapped);
    native::Pages survivor;
    CHECK(survivor.reserve(native::page_pool, 1, true));
    CHECK(native::retain_page_reference(frame));
    CHECK(survivor.push_back({hw::user_begin + 0x10000, frame.address, 3}, frame));
    CHECK(native::shared_files.info(file).value().aliases == 2);
    const auto original = fixture.resources.native_space;
    mock::fail_destroy_root = original.root;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    auto* saved = quarantine_for(original);
    CHECK(saved && saved->pin_complete && fixture.resources.native_pages.empty());
    CHECK(native::shared_files.info(file).value().aliases == 1);
    CHECK(native::page_pool.reference_count(frame.address) == 2);
    const auto pins = native::page_pool.pinned_count();
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(native::shared_files.info(file).value().aliases == 1);
    CHECK(native::page_pool.reference_count(frame.address) == 2 && native::page_pool.pinned_count() == pins);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::discharged);
    }
    CHECK(native::shared_files.release_description(file));
    mock::fail_destroy_root = 0;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(!quarantine_for(original) && native::page_pool.pinned_count() == 0);
    CHECK(native::shared_files.info(file).value().aliases == 1);
    CHECK(native::page_pool.reference_count(frame.address) == 2);
    hw::AddressSpace empty;
    native::release(empty, survivor);
    CHECK(!native::shared_files.valid(file) && native::shared_files.ledger().files == 0);
    CHECK(native::page_pool.used_count() == 0 && mock::live_spaces() == 0);
    native::runtime_failure = {};
}

void check_alias_discharge_is_consumed_before_failed_base_retirement()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    CHECK(
        native::
            native_mmap(fixture.resources, 0, hw::page_size, 3, posix::map_SHARED, 3, 0, nullptr, hw::page_size, file)
    );
    CHECK(native::shared_files.release_description(file));
    native::SharedMemoryFilesFaultProbe::final_release(native::shared_files, true);
    const auto original = fixture.resources.native_space;
    mock::fail_destroy_root = original.root;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    auto* saved = quarantine_for(original);
    CHECK(saved && native::shared_files.ledger().retiring_files == 1);
    CHECK(native::shared_files.ledger().aliases == 0 && native::page_pool.reference_count(frame.address) == 1);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::discharged);
    }
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(native::shared_files.ledger().retiring_files == 1 && native::page_pool.reference_count(frame.address) == 1);
    native::SharedMemoryFilesFaultProbe::final_release(native::shared_files, false);
    CHECK(native::shared_files.retry_retirement());
    CHECK(native::page_pool.reference_count(frame.address) == 0 && native::page_pool.pending_count() == 3);
    mock::fail_destroy_root = 0;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(native::shared_files.ledger().files == 0 && native::page_pool.used_count() == 0);
    CHECK(mock::live_spaces() == 0);
    native::runtime_failure = {};
}

void check_write_seal_requires_retired_table_pins()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    const auto mapped = native::native_mmap(
        fixture.resources,
        0,
        hw::page_size,
        3,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(mapped);
    const auto original = fixture.resources.native_space;
    mock::fail_destroy_root = original.root;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    auto* saved = quarantine_for(original);
    CHECK(saved && saved->pin_complete && !saved->table_retired);
    CHECK(fixture.resources.native_pages.empty());
    CHECK(native::shared_files.info(file).value().aliases == 0);
    CHECK(native::page_pool.reference_count(frame.address) == 1);
    CHECK(native::page_pool.pin_count(frame).value() == 1);
    CHECK(mock::page(original, mapped.value())->flags == (hw::page_read | hw::page_write));
    CHECK(native::shared_files.add_seals(file, 8).code() == StatusCode::busy);
    CHECK(native::shared_files.add_seals(file, 8 | 1).code() == StatusCode::busy);
    CHECK(native::shared_files.info(file).value().seals == 6);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::discharged);
    }
    const auto releases = native::page_pool.releases();
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(native::shared_files.info(file).value().aliases == 0);
    CHECK(native::page_pool.reference_count(frame.address) == 1);
    CHECK(native::page_pool.pin_count(frame).value() == 1);
    CHECK(native::page_pool.releases() == releases);
    mock::fail_destroy_root = 0;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(!quarantine_for(original) && !mock::live_spaces());
    CHECK(native::page_pool.pin_count(frame).value() == 0);
    CHECK(native::page_pool.user_count() == 1 && native::shared_files.info(file).value().aliases == 0);
    CHECK(native::shared_files.add_seals(file, 8));
    CHECK(native::shared_files.info(file).value().seals == 14);
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    CHECK(
        native::page_pool.reference_count(frame.address) == 1 && native::shared_files.info(file).value().aliases == 0
    );
    CHECK(native::shared_files.release_description(file));
    CHECK(!native::page_pool.valid(frame) && !native::page_pool.pin_count(frame));
    CHECK(native::page_pool.used_count() == 0);
    native::runtime_failure = {};
}

void check_write_seal_mapping_refusals_are_read_only()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    reinterpret_cast<std::byte*>(frame.address)[0] = std::byte{'S'};
    const auto before_seal = native::native_mmap(
        fixture.resources,
        0,
        hw::page_size,
        posix::prot_READ,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(before_seal);
    CHECK(native::shared_files.add_linux_seals(file, 16));
    CHECK(native::shared_files.check_write(file, 1).code() == StatusCode::permission);
    CHECK(
        native::native_mprotect(
            fixture.resources,
            before_seal.value(),
            hw::page_size,
            posix::prot_READ | posix::prot_WRITE
        )
    );
    auto after = native::native_mmap(
        fixture.resources,
        0,
        hw::page_size,
        posix::prot_READ,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(
        after
        && native::native_mprotect(
               fixture.resources,
               after.value(),
               hw::page_size,
               posix::prot_READ | posix::prot_WRITE
           )
                   .code()
               == StatusCode::denied
    );
    CHECK(native::native_munmap(fixture.resources, after.value(), hw::page_size));
    CHECK(native::shared_files.add_seals(file, 8 | 1).code() == StatusCode::busy);
    CHECK(native::shared_files.info(file).value().seals == 22);
    CHECK(native::native_mprotect(fixture.resources, before_seal.value(), hw::page_size, posix::prot_NONE));
    CHECK(!mock::page(fixture.resources.native_space, before_seal.value()));
    CHECK(native::shared_files.add_seals(file, 8).code() == StatusCode::busy);
    CHECK(native::shared_files.info(file).value().seals == 22);
    CHECK(native::native_munmap(fixture.resources, before_seal.value(), hw::page_size));
    CHECK(native::shared_files.info(file).value().aliases == 0 && native::page_pool.pin_count(frame).value() == 0);
    CHECK(native::shared_files.add_seals(file, 8));

    const auto anonymous = fixture.map(2 * hw::page_size, 0, posix::prot_READ);
    CHECK(anonymous);
    const auto address = anonymous.value(), shared_address = address + hw::page_size;
    const auto sealed = native::native_mmap(
        fixture.resources,
        shared_address,
        hw::page_size,
        posix::prot_READ,
        posix::map_SHARED | posix::map_FIXED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(sealed && sealed.value() == shared_address);
    CHECK(native::shared_files.add_seals(file, 8));
    const auto original = fixture.resources.native_space;
    const auto* anonymous_owner = native::owned_frame(fixture.resources.native_pages, *mock::page(original, address));
    CHECK(anonymous_owner);
    const auto anonymous_frame = *anonymous_owner;
    const auto allocations = native::page_pool.allocations(), releases = native::page_pool.releases();
    const auto users = native::page_pool.user_count(), objects = native::page_pool.object_count();
    const auto aliases = native::shared_files.info(file).value().aliases;
    const auto references = native::page_pool.reference_count(frame.address);
    const auto spaces = mock::live_spaces();
    CHECK(
        native::
            native_mmap(fixture.resources, 0, hw::page_size, 3, posix::map_SHARED, 3, 0, nullptr, hw::page_size, file)
                .status()
                .code()
        == StatusCode::permission
    );
    CHECK(
        native::native_mmap(
            fixture.resources,
            address,
            hw::page_size,
            3,
            posix::map_SHARED | posix::map_FIXED,
            3,
            0,
            nullptr,
            hw::page_size,
            file
        )
            .status()
            .code()
        == StatusCode::permission
    );
    CHECK(
        native::native_mmap(
            fixture.resources,
            shared_address,
            hw::page_size,
            3,
            posix::map_SHARED | posix::map_FIXED,
            3,
            0,
            nullptr,
            hw::page_size,
            file
        )
            .status()
            .code()
        == StatusCode::permission
    );
    CHECK(
        native::native_mprotect(fixture.resources, shared_address, hw::page_size, posix::prot_WRITE).code()
        == StatusCode::denied
    );
    CHECK(native::native_mprotect(fixture.resources, address, 2 * hw::page_size, 3).code() == StatusCode::denied);
    CHECK(native::same_space(fixture.resources.native_space, original));
    CHECK(mock::page(original, address)->physical_address == anonymous_frame.address);
    CHECK(mock::page(original, address)->flags == hw::page_read);
    CHECK(mock::page(original, shared_address)->physical_address == frame.address);
    CHECK(mock::page(original, shared_address)->flags == hw::page_read);
    CHECK(!fixture.resources.memory.allows_user_access(address, 1, memory::page_write));
    CHECK(!fixture.resources.memory.allows_user_access(shared_address, 1, memory::page_write));
    CHECK(native::page_pool.allocations() == allocations && native::page_pool.releases() == releases);
    CHECK(native::page_pool.user_count() == users && native::page_pool.object_count() == objects);
    CHECK(
        native::shared_files.info(file).value().aliases == aliases
        && native::shared_files.info(file).value().seals == 30
    );
    CHECK(
        native::page_pool.reference_count(frame.address) == references
        && native::page_pool.pin_count(frame).value() == 0
    );
    CHECK(mock::live_spaces() == spaces && reinterpret_cast<const std::byte*>(frame.address)[0] == std::byte{'S'});
    CHECK(native::native_mprotect(fixture.resources, shared_address, hw::page_size, posix::prot_NONE));
    CHECK(!mock::page(fixture.resources.native_space, shared_address));
    CHECK(native::native_mprotect(fixture.resources, shared_address, hw::page_size, posix::prot_READ));
    CHECK(native::shared_files.release_description(file));
    CHECK(mock::page(fixture.resources.native_space, shared_address)->physical_address == frame.address);
    CHECK(reinterpret_cast<const std::byte*>(frame.address)[0] == std::byte{'S'});
    CHECK(native::native_munmap(fixture.resources, address, 2 * hw::page_size));
    CHECK(!native::shared_files.valid(file) && !native::page_pool.valid(frame));
}

void check_partial_pin_retirement_preserves_failed_token()
{
    Fixture fixture;
    const auto original = fixture.resources.native_space;
    mock::fail_destroy_root = original.root;
    native::release(fixture.resources.native_space, fixture.resources.native_pages);
    auto* saved = quarantine_for(original);
    CHECK(saved && saved->pages.size() == 2 && saved->pinned_count == 2);
    const auto failed = *saved->pages.frame(1);
    // The registry state is the allocator descriptor; skewing its generation
    // makes the retained token stale exactly like a rejected canonical handle.
    auto* registry = native::native_frames.descriptor(failed);
    CHECK(registry);
    ++registry->generation;
    mock::fail_destroy_root = 0;
    auto retired = original;
    CHECK(!native::retire_space(retired, fixture.resources.native_pages));
    CHECK(!retired.root && saved->used && saved->table_retired);
    CHECK(!saved->pin_held(0) && saved->pin_held(1) && saved->pinned_count == 1);
    CHECK(saved->pages.size() == 2 && saved->pages.frame(1)->generation == failed.generation);
    CHECK(native::page_pool.user_count() == 1 && native::page_pool.pinned_count() == 1);
    // The first token is already physically retired. A retry must skip it,
    // rather than fail on its now-stale generation or unpin a reused address.
    registry->generation = failed.generation;
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && native::page_pool.used_count() == 0 && mock::live_spaces() == 0);
    fixture.resources.native_space = {};
    native::runtime_failure = {};
}

void check_incomplete_quarantine_keeps_all_owner_edges()
{
    Fixture fixture;
    const auto original = fixture.resources.native_space;
    auto* token = const_cast<memory::PhysicalFrame*>(fixture.resources.native_pages.frame(1));
    CHECK(token);
    const auto generation = token->generation;
    ++token->generation;
    CHECK(!native::quarantine(original, fixture.resources.native_pages));
    auto* saved = quarantine_for(original);
    CHECK(saved && saved->used && !saved->pin_complete && saved->pinned_count == 1);
    CHECK(fixture.resources.native_pages.empty() && mock::used_frames() == 2 && mock::live_spaces() == 1);
    CHECK(!native::discharge_quarantine(*saved, true));
    CHECK(native::page_pool.reference_count(saved->pages[0].physical_address) == 1);
    CHECK(native::page_pool.reference_count(saved->pages[1].physical_address) == 1);
    for (usize index = 0; index < saved->pages.size(); ++index)
    {
        CHECK(saved->ownership(index) == native::QuarantinedSpace::Ownership::pending);
    }
    const_cast<memory::PhysicalFrame*>(saved->pages.frame(1))->generation = generation;
    CHECK(native::retire_space(fixture.resources.native_space, fixture.resources.native_pages));
    CHECK(!saved->used && native::page_pool.used_count() == 0 && mock::live_spaces() == 0);
    native::runtime_failure = {};
}

void check_missing_and_stale_tokens_refuse_without_mutation()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    const auto original = resources.native_space;
    const auto records = resources.native_pages.size();
    const auto users = native::page_pool.user_count();
    auto* frame = const_cast<memory::PhysicalFrame*>(resources.native_pages.frame(0));
    CHECK(frame);
    const auto generation = frame->generation;
    ++frame->generation;
    // A change checks the pages it touches; the whole directory is checked when it goes.
    CHECK(
        native::native_mmap(resources, hw::user_begin, hw::page_size, 3, 0x32, ~uptr{0}, 0).status().code()
        == StatusCode::fault
    );
    CHECK(native::native_munmap(resources, hw::user_begin, hw::page_size).code() == StatusCode::fault);
    CHECK(native::native_mprotect(resources, hw::user_begin, hw::page_size, 1).code() == StatusCode::fault);
    native::release(resources.native_space, resources.native_pages);
    CHECK(!native::runtime_failure && resources.native_pages.size() == records);
    CHECK(native::page_pool.user_count() == users && native::same_space(resources.native_space, original));
    frame->generation = generation;
    native::runtime_failure = {};
    native::Pages missing;
    CHECK(missing.reserve(native::page_pool, records));
    for (const auto& page : resources.native_pages)
    {
        CHECK(missing.push_back(page));
    }
    resources.native_pages.swap(missing);
    CHECK(fixture.map(hw::page_size).status().code() == StatusCode::fault);
    CHECK(native::native_munmap(resources, hw::user_end - hw::page_size, hw::page_size).code() == StatusCode::fault);
    native::release(resources.native_space, resources.native_pages);
    CHECK(!native::runtime_failure && resources.native_pages.size() == records);
    CHECK(native::page_pool.user_count() == users && native::same_space(resources.native_space, original));
    resources.native_pages.swap(missing);
    CHECK(missing.clear());
    native::runtime_failure = {};
}

native::QuarantinedSpace* retained_range()
{
    native::QuarantinedSpace* result{};
    for (auto& saved : native::quarantined_spaces)
    {
        if (saved.used && saved.table_retired)
        {
            CHECK(!result);
            result = &saved;
        }
    }
    return result;
}

void check_range_owner_states(native::QuarantinedSpace& saved, usize pending, usize discharged, usize borrowed)
{
    usize actual_pending{}, actual_discharged{}, actual_borrowed{};
    for (usize index = 0; index < saved.pages.size(); ++index)
    {
        actual_pending += saved.ownership(index) == native::QuarantinedSpace::Ownership::pending;
        actual_discharged += saved.ownership(index) == native::QuarantinedSpace::Ownership::discharged;
        actual_borrowed += saved.ownership(index) == native::QuarantinedSpace::Ownership::borrowed;
        CHECK(!saved.pin_held(index));
    }
    CHECK(actual_pending == pending && actual_discharged == discharged && actual_borrowed == borrowed);
}

void check_metadata_retry_after_owner_release()
{
    Fixture fixture;
    const auto users = native::page_pool.user_count();
    const auto objects = native::page_pool.object_count();
    auto image = modeled_image();
    const auto count = native::MappingPagesFaultProbe::set_frame_pages(image.pages, 0);
    CHECK(!image.retire());
    auto* saved = retained_range();
    CHECK(saved && native::page_pool.user_count() == users);
    check_range_owner_states(*saved, 0, 2, 0);
    native::MappingPagesFaultProbe::set_frame_pages(saved->pages, count);
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && native::page_pool.object_count() == objects && native::page_pool.user_count() == users);
    native::runtime_failure = {};
}

void check_range_rollback_retains_unconsumed_owners()
{
    Fixture fixture;
    const auto mapped = fixture.map(2 * hw::page_size, hw::user_begin + 0x10000);
    CHECK(mapped);
    auto& resources = fixture.resources;
    const auto original = resources.native_space;
    const auto users = native::page_pool.user_count();
    const auto old_first = mock::page(original, mapped.value())->physical_address;
    reinterpret_cast<unsigned char*>(old_first)[0] = 77;
    mock::fail_update = true;
    native::NativePagePoolFaultProbe::all_releases(native::page_pool, true);
    CHECK(!native::native_mmap(
        resources,
        mapped.value(),
        2 * hw::page_size,
        3,
        posix::map_PRIVATE | posix::map_ANONYMOUS | posix::map_POPULATE | posix::map_FIXED,
        ~uptr{0},
        0
    ));
    auto* saved = retained_range();
    CHECK(saved && saved->pages.exact_frames());
    check_range_owner_states(*saved, 2, 0, 0);
    CHECK(native::page_pool.user_count() == users + 2 && mock::live_spaces() == 1);
    CHECK(native::same_space(resources.native_space, original));
    CHECK(mock::page(original, mapped.value())->physical_address == old_first);
    CHECK(reinterpret_cast<unsigned char*>(old_first)[0] == 77);
    for (const auto& page : resources.native_pages)
    {
        CHECK(native::page_pool.reference_count(page.physical_address) == 1);
    }
    native::NativePagePoolFaultProbe::all_releases(native::page_pool, false);
    mock::fail_update = false;
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && native::page_pool.user_count() == users && mock::live_spaces() == 1);
    CHECK(reinterpret_cast<unsigned char*>(old_first)[0] == 77);
    native::runtime_failure = {};
}

void check_fixed_replacement_retains_only_failed_removed_owner()
{
    Fixture fixture;
    const auto mapped = fixture.map(3 * hw::page_size, hw::user_begin + 0x10000);
    CHECK(mapped);
    auto& resources = fixture.resources;
    const auto old_address = mock::page(resources.native_space, mapped.value())->physical_address;
    const auto old = *native::page_pool.handle(old_address);
    const auto users = native::page_pool.user_count();
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, old, 1);
    auto replacement = native::native_mmap(
        resources,
        mapped.value(),
        2 * hw::page_size,
        3,
        posix::map_PRIVATE | posix::map_ANONYMOUS | posix::map_POPULATE | posix::map_FIXED,
        ~uptr{0},
        0
    );
    CHECK(replacement && replacement.value() == mapped.value());
    CHECK(!native::runtime_failure);
    auto* saved = retained_range();
    CHECK(saved);
    check_range_owner_states(*saved, 1, 1, 0);
    CHECK(native::page_pool.valid(old) && native::page_pool.reference_count(old.address) == 1);
    CHECK(native::page_pool.user_count() == users + 1);
    CHECK(mock::page(resources.native_space, mapped.value())->physical_address != old.address);
    for (const auto& page : resources.native_pages)
    {
        CHECK(native::page_pool.reference_count(page.physical_address) == 1);
    }
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && !native::page_pool.valid(old) && native::page_pool.user_count() == users);
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, {}, 0);
    native::runtime_failure = {};
}

void check_munmap_retains_only_failed_removed_owner()
{
    Fixture fixture;
    const auto mapped = fixture.map(4 * hw::page_size);
    CHECK(mapped);
    auto& resources = fixture.resources;
    const auto old_address = mock::page(resources.native_space, mapped.value() + hw::page_size)->physical_address;
    const auto old = *native::page_pool.handle(old_address);
    const auto users = native::page_pool.user_count();
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, old, 1);
    CHECK(native::native_munmap(resources, mapped.value(), 3 * hw::page_size));
    CHECK(!native::runtime_failure);
    auto* saved = retained_range();
    CHECK(saved);
    check_range_owner_states(*saved, 1, 2, 0);
    CHECK(!mock::page(resources.native_space, mapped.value()));
    CHECK(mock::page(resources.native_space, mapped.value() + 3 * hw::page_size));
    CHECK(native::page_pool.valid(old) && native::page_pool.reference_count(old.address) == 1);
    CHECK(native::page_pool.user_count() == users - 2);
    for (const auto& page : resources.native_pages)
    {
        CHECK(native::page_pool.reference_count(page.physical_address) == 1);
    }
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && !native::page_pool.valid(old) && native::page_pool.user_count() == users - 3);
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, {}, 0);
    native::runtime_failure = {};
}

void check_range_retirement_capacity_preflight_is_read_only()
{
    Fixture fixture;
    CHECK(fixture.map(hw::page_size));
    auto& resources = fixture.resources;
    const auto original = resources.native_space;
    const auto allocation_count = native::page_pool.allocations();
    const auto release_count = native::page_pool.releases();
    const auto users = native::page_pool.user_count();
    std::array<native::QuarantinedSpace*, native::quarantined_spaces.size()> holds{};
    for (auto& row : holds)
    {
        row = native::reserve_quarantine();
        CHECK(row && row->reserved && row->pages.empty());
    }
    CHECK(!native::reserve_quarantine());
    CHECK(fixture.map(hw::page_size).status().code() == StatusCode::no_memory);
    CHECK(native::native_munmap(resources, hw::user_begin, hw::page_size).code() == StatusCode::no_memory);
    CHECK(native::same_space(resources.native_space, original) && resources.native_pages.size() == 3);
    CHECK(native::page_pool.user_count() == users && mock::live_spaces() == 1);
    CHECK(native::page_pool.allocations() == allocation_count && native::page_pool.releases() == release_count);
    for (auto* row : holds)
    {
        native::cancel_quarantine(*row);
    }
    CHECK(native::quarantined_spaces.begin() == native::quarantined_spaces.end());
}

void check_shared_file_write_request_uses_existing_rw_ptes()
{
    Fixture fixture;
    const auto file = shared_file();
    const auto frame = native::shared_files.page(file, 0).value();
    const auto mapped = native::native_mmap(
        fixture.resources,
        0,
        hw::page_size,
        posix::prot_WRITE,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size,
        file
    );
    CHECK(mapped);
    const auto aliases = native::shared_files.info(file).value().aliases;
    const auto references = native::page_pool.reference_count(frame.address);
    CHECK(mock::page(fixture.resources.native_space, mapped.value())->flags == (hw::page_read | hw::page_write));
    CHECK(native::native_mprotect(fixture.resources, mapped.value(), hw::page_size, posix::prot_NONE));
    CHECK(!mock::page(fixture.resources.native_space, mapped.value()));
    CHECK(native::native_mprotect(fixture.resources, mapped.value(), hw::page_size, posix::prot_WRITE));
    CHECK(mock::page(fixture.resources.native_space, mapped.value())->physical_address == frame.address);
    CHECK(mock::page(fixture.resources.native_space, mapped.value())->flags == (hw::page_read | hw::page_write));
    const auto original = fixture.resources.native_space;
    CHECK(!native::native_mprotect(fixture.resources, mapped.value(), hw::page_size, hw::page_execute));
    CHECK(native::same_space(fixture.resources.native_space, original));
    CHECK(native::shared_files.info(file).value().aliases == aliases);
    CHECK(native::page_pool.reference_count(frame.address) == references);
    CHECK(native::shared_files.release_description(file));
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, frame, 1);
    CHECK(native::native_munmap(fixture.resources, mapped.value(), hw::page_size));
    CHECK(!native::runtime_failure);
    auto* saved = retained_range();
    CHECK(saved);
    check_range_owner_states(*saved, 1, 0, 0);
    CHECK(native::shared_files.info(file).value().aliases == aliases);
    CHECK(!native::shared_files.info(file).value().description);
    CHECK(native::page_pool.reference_count(frame.address) == references);
    CHECK(native::retry_quarantined_retirement());
    CHECK(!saved->used && !native::page_pool.valid(frame));
    CHECK(native::shared_files.ledger().files == 0);
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, {}, 0);
    native::runtime_failure = {};
}

void check_module_mapping_protection()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    resources.personality = sched::UserPersonality::linux;

    struct Operations final : ModuleFileOperations
    {
        usize closes{}, releases{};

        void map_close(ModuleFile&, void*) override
        {
            ++closes;
        }

        void release(ModuleFile&) override
        {
            ++releases;
        }
    } operations;

    auto file = fs::kernel_module_files.create_anonymous(0, operations, nullptr, 2, "picture");
    CHECK(file);
    constexpr uptr base = hw::user_begin + 0x2000000;
    constexpr uptr picture = base + hw::page_size;
    constexpr usize length = 2 * hw::page_size;
    auto& table = native::module_mappings;
    auto ordinary = table.add(&resources, base, 1, file.value(), &operations, 0, hw::page_read);
    CHECK(ordinary && table.backend().reference(file.value()));
    auto reader = table.add(&resources, picture, 2, file.value(), &operations, 1, hw::page_read, true);
    CHECK(reader);
    const auto generation = table.area(reader.value())->generation;
    CHECK(native::native_mprotect(resources, picture, length, posix::prot_WRITE).code() == StatusCode::denied);
    CHECK(
        native::native_mprotect(resources, picture, length, posix::prot_READ | posix::prot_WRITE).code()
        == StatusCode::denied
    );
    CHECK(
        native::native_mprotect(resources, base, length + hw::page_size, posix::prot_WRITE).code() == StatusCode::denied
    );
    CHECK(native::native_mprotect(resources, base, hw::page_size, posix::prot_WRITE).code() == StatusCode::unsupported);
    CHECK(
        native::native_mprotect(resources, picture, hw::page_size, posix::prot_WRITE).code()
        == StatusCode::invalid_argument
    );
    CHECK(table.area(reader.value())->generation == generation && table.area(reader.value())->flags == hw::page_read);
    CHECK(table.area(ordinary.value())->flags == hw::page_read);
    // Both a refused callback and a fault without access must drop their pins.
    native::ModuleFaultResult fault{};
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, picture};
    CHECK(!native::resolve_user_fault(resources, trap, 0, &fault));
    CHECK(fault == native::ModuleFaultResult::bus_error);
    CHECK(native::native_mprotect(resources, picture, length, posix::prot_NONE));
    CHECK(native::resolve_module_fault(resources, picture, 0) == native::ModuleFaultResult::segmentation);
    CHECK(table.detach(&resources));
    CHECK(operations.closes == 2 && operations.releases == 1);
}

namespace mock
{
usize remaps{};
usize protects{};
uptr device_clear_root{};
bool fail_remap{};
} // namespace mock

namespace ok::arch::execution
{
// Records are the mock translation, as for the software-refill backends.
Status remap(const AddressSpace& space, const PageMapping& mapping)
{
    if (mock::fail_remap)
    {
        return Status::busy("injected remap failure");
    }
    CHECK(
        space.slot < mock::spaces.size() && mock::spaces[space.slot].live
        && mock::spaces[space.slot].generation == space.generation
    );
    CHECK(mock::page(space, mapping.virtual_address) == &mapping);
    ++mock::remaps;
    return Status::success();
}

// One call for a run of records (fork); each accessible record is checked
// like remap() but counted once for the whole run.
Status protect(const AddressSpace& space, MappingView mappings)
{
    if (mock::fail_remap)
    {
        return Status::busy("injected protect failure");
    }
    for (const auto& mapping : mappings)
    {
        if (mapping.flags)
        {
            CHECK(mock::page(space, mapping.virtual_address) == &mapping);
        }
    }
    ++mock::protects;
    return Status::success();
}

// Driver-backed pages are not modeled here (tests/host/module_mappings_tests.cpp).
Status insert_device_page(const AddressSpace&, const PageMapping&)
{
    return Status::unsupported("driver-backed pages are not modeled by the VM mock");
}

Result<usize> clear_device_pages(const AddressSpace& space, uptr, usize)
{
    mock::device_clear_root = space.root;
    return usize{0};
}
} // namespace ok::arch::execution

// Exec closes the old image's module file mappings before the new space is
// published: clearing their pages by address must not meet the new image's.
void check_exec_closes_module_mappings()
{
    Fixture fixture;

    struct Operations final : ModuleFileOperations
    {
        void release(ModuleFile&) override
        {
        }
    } operations;

    ModuleFile file{};
    file.operations = &operations;
    const uptr address = hw::user_begin + 0x2000000;
    CHECK(native::module_mappings.add(&fixture.resources, address, 2, &file, &file, 0, hw::page_read));
    auto old = native::ImageRetirementReservation::reserve();
    CHECK(old);
    auto image = modeled_image();
    mock::device_clear_root = ~uptr{0};
    usize areas = 1;
    // The file is no open one of the table: only its reference is refused.
    CHECK(
        native::retire_then_install(
            fixture.resources,
            image,
            old.value(),
            [&]
            {
                areas = native::module_mappings.statistics().areas;
                return Status::fault("modeled end");
            }
        ).code()
        == StatusCode::fault
    );
    CHECK(!areas && !mock::device_clear_root);
    native::runtime_failure = Status::success();
}

// A range with module mappings beside native pages: a refusal, which only the
// native part can give, leaves both as they were.
void check_mixed_ranges_change_together()
{
    Fixture fixture;
    auto& resources = fixture.resources;

    struct Operations final : ModuleFileOperations
    {
        void release(ModuleFile&) override
        {
        }
    } operations;

    ModuleFile file{};
    file.operations = &operations;
    constexpr uptr step = hw::page_size;
    const uptr address = hw::user_begin + 0x2000000;
    auto& areas = native::module_mappings;
    CHECK(fixture.map(step, address, 1).value() == address);
    const auto slot = areas.add(&resources, address + step, 1, &file, &file, 0, hw::page_read);
    CHECK(slot);
    const auto unchanged = [&]
    {
        const auto area = areas.area(slot.value());
        const auto* page = mock::page(resources.native_space, address);
        return area && area->flags == hw::page_read && area->begin == address + step && page
               && !(page->flags & hw::page_write);
    };
    mock::fail_update = true;
    CHECK(native::native_mprotect(resources, address, 2 * step, 3).code() == StatusCode::no_memory && unchanged());
    CHECK(native::native_munmap(resources, address, 2 * step).code() == StatusCode::no_memory && unchanged());
    CHECK(
        native::native_mmap_module(resources, address, 2 * step, true, &file, &file, 8, hw::page_read, false)
            .status()
            .code()
        == StatusCode::no_memory
    );
    CHECK(
        native::native_mmap_module(
            resources,
            address + step,
            step,
            true,
            &file,
            &file,
            8,
            hw::page_read,
            false,
            0,
            false,
            true
        )
            .status()
            .code()
        == StatusCode::already_exists
    );
    CHECK(unchanged() && areas.areas_of(&resources) == 1);
    mock::fail_update = false;
    CHECK(native::native_mprotect(resources, address, 2 * step, 3));
    CHECK(areas.area(slot.value())->flags & hw::page_write);
    CHECK(mock::page(resources.native_space, address)->flags & hw::page_write);
    // The file is no open one of the table, so giving its reference back is all
    // that fails here.
    CHECK(!native::native_munmap(resources, address, 2 * step));
    CHECK(!areas.areas_of(&resources) && !mock::page(resources.native_space, address));
}

// MAP_FIXED over module mappings removes them only once nothing but the page
// tables can refuse.
void check_fixed_map_keeps_modules_on_refusal()
{
    Fixture fixture;
    auto& resources = fixture.resources;

    struct Operations final : ModuleFileOperations
    {
        void release(ModuleFile&) override
        {
        }
    } operations;

    ModuleFile file{};
    file.operations = &operations;
    const uptr address = hw::user_begin + 0x2000000;
    auto& areas = native::module_mappings;
    CHECK(areas.add(&resources, address, 1, &file, &file, 0, hw::page_read));
    resources.limits.address_space.current = 0;
    CHECK(!native::native_mmap(resources, address, hw::page_size, 3, 0x32, ~uptr{0}, 0));
    CHECK(areas.areas_of(&resources) == 1);
    // Nor when the new memory map has no room for one more area.
    resources.limits.address_space.current = resources.limits.address_space.maximum;
    for (usize i = 0; resources.memory.area_count() < sched::max_memory_areas; ++i)
    {
        CHECK(resources.memory.add_area(
            {address + (i + 1) * 2 * hw::page_size, hw::page_size, memory::page_read | memory::page_user}
        ));
    }
    CHECK(
        native::native_mmap(resources, address, hw::page_size, 3, 0x32, ~uptr{0}, 0).status().code()
        == StatusCode::no_memory
    );
    CHECK(areas.areas_of(&resources) == 1);
    CHECK(native::page_memory_map(resources.native_pages, resources.memory = sched::MemoryMap{&native::page_pool}));
    CHECK(!areas.detach(&resources) && !areas.areas_of(&resources));
}

#ifdef OK_NATIVE_COW_FORK
struct ForkOwner
{
    sched::ProcessResources* value;

    sched::ProcessResources& resources()
    {
        return *value;
    }
};

// Mirrors the runtime fork loop: shared frames gain an alias reference,
// private frames are shared copy-on-write, then the parent withholds writes.
void fork_resources(sched::ProcessResources& parent, sched::ProcessResources& child)
{
    CHECK(child.native_pages.reserve(native::page_pool, parent.native_pages.size(), true));
    for (const auto& page : parent.native_pages)
    {
#ifdef OK_MEMORY_PRESSURE
        if (page.packed())
        {
            CHECK(native::packed_pages.retain(native::page_pool, page.block_id));
            CHECK(child.native_pages.push_back(page, {}));
            continue;
        }
#endif
        const auto* frame = native::owned_frame(parent.native_pages, page);
        CHECK(frame);
        if (native::shared_pool_page(parent.native_pages, page))
        {
            CHECK(native::retain_page_reference(*frame));
            CHECK(child.native_pages.push_back(page, *frame));
        }
        else
        {
            CHECK(native::share_private_page(child.native_pages, page, *frame, native::page_pool));
        }
    }
    auto space = native::create_page_space(child.native_pages);
    CHECK(space);
    child.native_space = space.value();
    CHECK(native::page_memory_map(child.native_pages, child.memory));
    CHECK(native::withhold_shared_writes(parent.native_pages, parent.native_space, native::page_pool));
}

#ifdef OK_ARCH_TARGET_X86_64
void check_image_fault_turns()
{
    static FileNode file;
    Fixture fixture;
    auto& r = fixture.resources;
    r.personality = sched::UserPersonality::linux;
    for (const auto mode : {1, 5})
    {
        const auto alias = native::native_mmap(
            r,
            0,
            hw::page_size,
            mode,
            posix::map_PRIVATE,
            4,
            0,
            &file,
            file.bytes.size(),
            {},
            false,
            file.bytes
        );
        CHECK(alias);
        hw::Trap trap{hw::TrapKind::page_fault, 14, 4, alias.value()};
        const auto attempt = [&] { return native::fault_once(r, trap, 0, nullptr, true); };
        const auto before = r.mm.translation_sequence.load();
        for (auto code : {0, 5, 6, 7, 12, 21, 22, 36})
        {
            trap.error_code = code;
            CHECK(!attempt().value());
        }
        trap.error_code = 20;
        if (mode == 1)
        {
            CHECK(!attempt().value());
            trap.error_code = 4;
        }
        const auto reserved = native::page_pool.reserved_count();
        mock::fail_update = true;
        CHECK(!attempt());
        mock::fail_update = false;
        CHECK(r.mm.translation_sequence.load() == before && native::page_pool.reserved_count() == reserved);
        native::process_cost = {};
        CHECK(attempt().value());
        CHECK(native::process_cost.lookups == 1 && native::process_cost.fault_holds == 1);
        const auto* page = mock::page(r.native_space, alias.value());
        CHECK(page && page->flags == mode && *reinterpret_cast<std::byte*>(page->physical_address) == file.bytes[0]);
        CHECK(!file.reads && r.mm.translation_sequence.load() == before + 1 && !attempt().value());
        CHECK(native::native_munmap(r, alias.value(), hw::page_size));
    }
}

void check_private_fault_turns()
{
    Fixture fixture;
    auto& parent = fixture.resources;
    const auto mapped = fixture.map(16 * hw::page_size);
    CHECK(mapped);
    sched::ProcessResources child;
    const auto initial = mock::used_frames();
    const auto protects = mock::protects;
    fork_resources(parent, child);
    CHECK(mock::used_frames() == initial && mock::protects == protects + 1);
    hw::Trap trap{hw::TrapKind::page_fault, 14, 7, mapped.value()};
    const auto attempt = [&] { return native::fault_once(child, trap, 0, nullptr, true); };
    for (auto code : {4, 6, 5, 15, 23})
    {
        trap.error_code = code;
        CHECK(!attempt().value());
    }
    trap.error_code = 7;
    const auto spare = native::page_pool.user_capacity_count() - native::page_pool.charged();
    CHECK(native::page_pool.reserve_user(spare));
    CHECK(attempt().status().code() == StatusCode::no_memory);
    CHECK(native::page_pool.cancel_user(spare));
    const auto before = child.mm.translation_sequence.load();
    const auto remaps = mock::remaps;
    native::process_cost = {};
    for (usize i = 0; i < 16; ++i)
    {
        trap.fault_address = mapped.value() + i * hw::page_size;
        const auto* source = mock::page(parent.native_space, trap.fault_address);
        CHECK(source->copy_on_write && native::page_pool.reference_count(source->physical_address) == 2);
        CHECK(attempt().value());
        const auto* target = mock::page(child.native_space, trap.fault_address);
        CHECK(target->physical_address != source->physical_address && target->flags == 3);
        *reinterpret_cast<u8*>(target->physical_address) = 42;
        CHECK(!*reinterpret_cast<u8*>(source->physical_address) && source->flags == 1);
        CHECK(native::page_pool.reference_count(source->physical_address) == 1);
    }
    CHECK(native::process_cost.lookups == 16 && native::process_cost.fault_holds == 16);
    CHECK(mock::used_frames() == initial + 16 && child.mm.translation_sequence.load() == before + 16);
    CHECK(mock::remaps == remaps + 16 && !attempt().value());
    trap.fault_address = hw::user_end - 8;
    CHECK(attempt().value() && mock::used_frames() == initial + 17);
    CHECK(native::fault_once(parent, trap, 0, nullptr, true).value());
    CHECK(mock::used_frames() == initial + 17);
    trap.fault_address = hw::user_begin;
    CHECK(!attempt().value());
    native::release(child.native_space, child.native_pages);
    CHECK(native::runtime_failure && mock::used_frames() == initial);
}
#endif

void check_copy_on_write_fork()
{
    Fixture fixture;
    auto& parent = fixture.resources;
    const auto private_page = fixture.map(hw::page_size);
    const auto shared_page = native::native_mmap(
        parent,
        0,
        hw::page_size,
        3,
        posix::map_SHARED | posix::map_ANONYMOUS | posix::map_POPULATE,
        ~uptr{0},
        0
    );
    CHECK(private_page && shared_page);
    auto* bytes =
        reinterpret_cast<unsigned char*>(mock::page(parent.native_space, private_page.value())->physical_address);
    for (usize i = 0; i < hw::page_size; ++i)
    {
        bytes[i] = static_cast<unsigned char>(i * 7 + 3);
    }
    const usize frames = mock::used_frames();
    const usize remaps = mock::remaps;
    const usize protects = mock::protects;

    sched::ProcessResources child;
    fork_resources(parent, child);
    CHECK(mock::used_frames() == frames);
    // Private writable pages, the stack page and the anonymous mapping, are
    // withheld through one protect over the parent's records (one quiesce).
    CHECK(mock::remaps == remaps && mock::protects == protects + 1);
    const auto* parent_record = mock::page(parent.native_space, private_page.value());
    const auto* child_record = mock::page(child.native_space, private_page.value());
    CHECK(parent_record->physical_address == child_record->physical_address);
    CHECK(parent_record->flags == hw::page_read && parent_record->copy_on_write);
    CHECK(child_record->flags == hw::page_read && child_record->copy_on_write);
    CHECK(native::intended_access(*child_record) == (hw::page_read | hw::page_write));
    CHECK(native::page_pool.reference_count(child_record->physical_address) == 2);
    CHECK(child.memory.allows_user_access(private_page.value(), 1, memory::page_write));
    CHECK(mock::page(child.native_space, shared_page.value())->flags == (hw::page_read | hw::page_write));
    CHECK(!mock::page(child.native_space, shared_page.value())->copy_on_write);
    const auto* text = mock::page(child.native_space, hw::user_begin);
    CHECK(text->flags == (hw::page_read | hw::page_execute) && !text->copy_on_write);

    // The child's write copies; the shared and read-only pages do not resolve.
    std::array<ForkOwner, 2> owners{{{&parent}, {&child}}};
    const auto spare = native::page_pool.user_capacity_count() - native::page_pool.charged();
    CHECK(native::page_pool.reserve_user(spare));
    CHECK(
        native::resolve_owner_write(owners, child.native_space, private_page.value(), native::page_pool).status().code()
        == StatusCode::no_memory
    );
    CHECK(child_record->copy_on_write && child_record->physical_address == parent_record->physical_address);
    CHECK(native::page_pool.reference_count(child_record->physical_address) == 2);
    CHECK(native::page_pool.cancel_user(spare));
    auto resolved =
        native::resolve_owner_write(owners, child.native_space, private_page.value() + 9, native::page_pool);
    CHECK(resolved && resolved.value() && mock::used_frames() == frames + 1);
    child_record = mock::page(child.native_space, private_page.value());
    CHECK(child_record->physical_address != parent_record->physical_address);
    CHECK(child_record->flags == (hw::page_read | hw::page_write) && !child_record->copy_on_write);
    CHECK(native::owned_frame(child.native_pages, *child_record));
    const auto* copy = reinterpret_cast<const unsigned char*>(child_record->physical_address);
    for (usize i = 0; i < hw::page_size; ++i)
    {
        CHECK(copy[i] == bytes[i]);
    }
    CHECK(native::page_pool.reference_count(parent_record->physical_address) == 1);
    for (const auto address : {private_page.value(), shared_page.value(), hw::user_begin})
    {
        resolved = native::resolve_owner_write(owners, child.native_space, address, native::page_pool);
        CHECK(resolved && !resolved.value());
    }

    // The parent is now the sole owner and regains write access in place.
    resolved = native::resolve_copy_on_write(
        parent.native_pages,
        parent.native_space,
        private_page.value(),
        native::page_pool
    );
    CHECK(resolved && resolved.value() && mock::used_frames() == frames + 1);
    parent_record = mock::page(parent.native_space, private_page.value());
    CHECK(parent_record->physical_address == reinterpret_cast<uptr>(bytes));
    CHECK(parent_record->flags == (hw::page_read | hw::page_write) && !parent_record->copy_on_write);

    // mprotect keeps write withheld while a private frame has another owner.
    CHECK(native::native_mprotect(child, hw::user_begin, hw::page_size, 3));
    text = mock::page(child.native_space, hw::user_begin);
    CHECK(text->flags == hw::page_read && text->copy_on_write);
    CHECK(child.memory.allows_user_access(hw::user_begin, 1, memory::page_write));
    CHECK(native::native_mprotect(child, hw::user_begin, hw::page_size, 1));
    text = mock::page(child.native_space, hw::user_begin);
    CHECK(text->flags == hw::page_read && !text->copy_on_write);

    // A failed remap is reported; the runtime treats it as fatal.
    const auto stack = hw::user_end - hw::page_size;
    mock::fail_remap = true;
    CHECK(!native::resolve_copy_on_write(child.native_pages, child.native_space, stack, native::page_pool));
    mock::fail_remap = false;
    CHECK(mock::page(child.native_space, stack)->copy_on_write);
    native::release(child.native_space, child.native_pages);
    CHECK(native::runtime_failure);
    CHECK(native::page_pool.reference_count(mock::page(parent.native_space, stack)->physical_address) == 1);
}

// The resolution behind a failed user access costs what is mapped, never the
// length asked for: a range past the user window resolves nothing, and one up
// to its end stops at the first page that is not mapped readable (a readv of
// 2^62 bytes once walked 2^50 pages here holding mm and the kernel lock).
void check_withheld_range_is_bounded()
{
    Fixture fixture;
    auto& parent = fixture.resources;
    const auto mapped = fixture.map(3 * hw::page_size);
    CHECK(mapped);
    sched::ProcessResources child;
    fork_resources(parent, child);
    const auto stack = hw::user_end - hw::page_size;
    const auto start = mapped.value();
    CHECK(mock::page(child.native_space, start)->copy_on_write && mock::page(child.native_space, stack)->copy_on_write);
    CHECK(!mock::page(child.native_space, start + 3 * hw::page_size));
    const usize frames = mock::used_frames();
    const usize remaps = mock::remaps;
    const auto sequence = child.mm.translation_sequence.load();
    {
        const sched::AddressSpaceGate::Hold hold(child.mm);
        auto resolved = native::resolve_withheld(child, child.native_space, start, usize{1} << 62);
        CHECK(resolved && resolved.value() == 0);
        resolved = native::resolve_withheld(child, child.native_space, start + 3 * hw::page_size, hw::page_size);
        CHECK(resolved && resolved.value() == 0);
        CHECK(mock::used_frames() == frames && mock::remaps == remaps);
        CHECK(child.mm.translation_sequence.load() == sequence);
        // Up to the end of the user window: the three pages before the hole
        // resolve, the stack page after it stays withheld.
        const auto updates = mock::updates;
        mock::fail_update = true;
        CHECK(!native::resolve_withheld(child, child.native_space, start, 3 * hw::page_size));
        mock::fail_update = false;
        CHECK(mock::used_frames() == frames && mock::page(child.native_space, start)->copy_on_write);
        native::process_cost = {};
        resolved = native::resolve_withheld(child, child.native_space, start + 5, hw::user_end - start - 5);
        CHECK(resolved && resolved.value() == 3);
        CHECK(!native::process_cost.owners && native::process_cost.lookups == 1);
        CHECK(mock::used_frames() == frames + 3 && mock::remaps == remaps && mock::updates == updates + 1);
        CHECK(child.mm.translation_sequence.load() == sequence + 1);
        for (usize page = 0; page < 3; ++page)
        {
            CHECK(!mock::page(child.native_space, start + page * hw::page_size)->copy_on_write);
        }
        CHECK(mock::page(child.native_space, stack)->copy_on_write);
        resolved = native::resolve_withheld(child, child.native_space, stack + 8, 8);
        CHECK(resolved && resolved.value() == 1 && !mock::page(child.native_space, stack)->copy_on_write);
    }
    native::release(child.native_space, child.native_pages);
    CHECK(native::runtime_failure);
}

// A page fault resumes when the page was withheld (resolved now), or when a
// translation changed in place since the entry began and the page now
// permits the access: a sibling that faulted on a page another thread was
// resolving (or that met the page unmapped while its new frame went in).
// Without such a change a fault on an accessible page is genuine.
void check_fault_resume_after_change()
{
    Fixture fixture;
    auto& parent = fixture.resources;
    const auto mapped = fixture.map(hw::page_size);
    CHECK(mapped);
    sched::ProcessResources child;
    fork_resources(parent, child);
    hw::Trap trap{};
    trap.kind = hw::TrapKind::page_fault;
    trap.fault_address = mapped.value() + 12;
    // Two threads fault on the withheld page before either is served.
    const auto before = child.mm.translation_sequence.load();
    const auto allocated = native::page_pool.allocations();
    const auto record = native::record_at(child.native_pages, mapped.value());
    auto& token = const_cast<memory::PhysicalFrame&>(*child.native_pages.frame(record));
    ++token.generation;
    CHECK(
        !native::resolve_copy_on_write(child.native_pages, child.native_space, trap.fault_address, native::page_pool)
    );
    --token.generation;
    CHECK(native::page_pool.allocations() == allocated && child.native_pages[record].copy_on_write);
    native::ModuleFaultResult file{};
    native::process_cost = {};
    CHECK(native::resolve_user_fault(child, trap, before, &file));
    CHECK(native::process_cost.lookups == 1 && native::process_cost.fault_holds == 1);
    CHECK(native::page_pool.allocations() == allocated + 1);
    native::process_cost = {};
    CHECK(native::resolve_user_fault(parent, trap, parent.mm.translation_sequence.load(), &file));
    CHECK(native::process_cost.lookups == 1 && native::process_cost.fault_holds == 1);
    CHECK(native::page_pool.allocations() == allocated + 1);
    CHECK(!mock::page(child.native_space, mapped.value())->copy_on_write);
    CHECK(child.mm.translation_sequence.load() == before + 1);
    CHECK(native::resolve_user_fault(child, trap, before));
    // Entered after the change: the same fault is genuine.
    CHECK(!native::resolve_user_fault(child, trap, before + 1));
    // A change elsewhere does not make an unmapped page accessible.
    trap.fault_address = mapped.value() + hw::page_size;
    CHECK(!native::resolve_user_fault(child, trap, before));
    native::release(child.native_space, child.native_pages);
    CHECK(native::runtime_failure);
}
#endif

// The areas are taken over from the previous ones except where a change was;
// they must be what the whole directory would give, after any change.
void check_areas_follow_the_records()
{
    Fixture fixture;
    auto& r = fixture.resources;
    // First fit finds places inside the window, so moves go up and down.
    const uptr window = hw::layout_base + 16 * 1024 * 1024;
    constexpr usize pages = 48;
    u32 state = 2463534242u;
    auto random = [&](usize limit)
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return usize{state} % limit;
    };
    usize done = 0, up = 0, down = 0, refused = 0;
    for (usize round = 0; round < 4000; ++round)
    {
        const usize first = random(pages), count = 1 + random(pages - first < 9 ? pages - first : 9);
        const uptr address = window + first * hw::page_size, protections[]{0, 1, 3};
        const uptr protection = protections[random(3)];
        bool ok = false;
        switch (random(6))
        {
            case 0:
            {
                const uptr flags = random(4) ? 0x32 : 0x31;
                ok = native::native_mmap(r, address, count * hw::page_size, protection, flags, ~uptr{0}, 0).ok();
                break;
            }
            case 1:
            case 5:
                ok = native::native_munmap(r, address, count * hw::page_size).ok();
                break;
            case 2:
                ok = native::native_mprotect(r, address, count * hw::page_size, protection).ok();
                break;
            case 3:
            {
                const auto to =
                    native::native_mremap(r, address, count * hw::page_size, (1 + random(9)) * hw::page_size, true);
                ok = to.ok();
                up += ok && to.value() > address;
                down += ok && to.value() < address;
                break;
            }
            default:
                ok = fixture.map(count * hw::page_size, 0, protection).ok();
        }
        ++(ok ? done : refused);
        // What went above the window goes again.
        CHECK(native::native_munmap(r, window + pages * hw::page_size, 4 * pages * hw::page_size));
        sched::MemoryMap whole;
        CHECK(native::page_memory_map(r.native_pages, whole) && whole.area_count() == r.memory.area_count());
        for (usize index = 0; index < whole.area_count(); ++index)
        {
            const auto &left = *whole.area(index), &right = *r.memory.area(index);
            CHECK(left.base == right.base && left.length == right.length && left.permissions == right.permissions);
        }
    }
    CHECK(done > 2000 && up > 20 && down > 20 && refused > 100);
    CHECK(native::native_munmap(r, window, pages * hw::page_size) && r.native_pages.size() == 2);
    CHECK(mock::used_frames() == 2 && native::runtime_failure);
}

template <abi::linux_user::Profile profile>
constexpr bool linux_map_bits()
{
    using P = abi::linux_user::Profile;
    constexpr bool mips = profile == P::mips || profile == P::mips64;
    constexpr u64 base = mips ? 0x802 : 0x22;
    constexpr u64 hints = mips ? 0x66400 : profile == P::ppc ? 0x31840 : 0x35800;
    constexpr u64 populate = mips ? 0x10000 : 0x8000;
    constexpr u64 lock = mips ? 0x8000 : profile == P::ppc ? 0x80 : 0x2000;
    constexpr auto decode = user::linux_bootstrap::mmap_flags<profile>;
    return decode(base | hints) == 0x22 && decode(base | hints | populate) == 0x22
           && decode(base | populate) == (0x22 | OK_MAP_POPULATE)
           && decode(base | lock | hints) == (0x22 | native::linux_map_locked) && decode(base | 0x100010) == 0x100032
           && !decode(base | (mips ? 0x1000 : 0x100)) && !decode(base | 0x80000) && !decode(base | 1) && !decode(0);
}

void check_linux_map_flags()
{
    using P = abi::linux_user::Profile;
    []<usize... I>(std::index_sequence<I...>)
    {
        static_assert((linux_map_bits<static_cast<P>(I)>() && ...));
    }(std::make_index_sequence<static_cast<usize>(P::count)>{});
    Fixture fixture;
    auto& r = fixture.resources;
    r.personality = sched::UserPersonality::linux;
    constexpr uptr at = hw::user_begin + 0x2000000, step = hw::page_size;
    auto map = [&](uptr hint, usize bytes, uptr extra, uptr prot = 3)
    {
        return native::native_mmap(
            r,
            hint,
            bytes,
            prot,
            user::linux_bootstrap::mmap_flags<P::x86_64>(0x22 | extra),
            ~uptr{0},
            0
        );
    };
    auto page = [&]() -> const auto& { return r.native_pages[native::record_at(r.native_pages, at)]; };
    for (const uptr invalid : {uptr{0}, hw::user_begin - step, hw::user_end, ~uptr{step - 1}})
    {
        CHECK(!map(invalid, step, 0x10) && !map(invalid, step, 0x100000));
        CHECK(!native::native_madvise(r, invalid, step, 4));
        CHECK(!native::native_mlock(r, invalid, step, true));
        CHECK(!native::native_munmap(r, invalid, step));
    }
    CHECK(map(at + 1, step, 0x100000).status().code() == StatusCode::invalid_argument);
    CHECK(map(at, step, 0x100000 | 0x39800).value() == at && page().deferred && !page().locked);
    CHECK(map(at - step, 2 * step, 0x100010).status().code() == StatusCode::already_exists);
    CHECK(page().deferred);
    r.limits.other[8].current = 0;
    CHECK(map(at, step, 0x2010).status().code() == StatusCode::permission);
    r.limits.other[8].current = step;
    CHECK(map(at, step + 1, 0x2010).status().code() == StatusCode::would_block);
    CHECK(page().deferred);
    CHECK(map(at, step, 0x12010).value() == at);
    CHECK(page().locked && !page().deferred && page().physical_address && mock::page(r.native_space, at));
    CHECK(native::native_madvise(r, at, step, 4).code() == StatusCode::invalid_argument);
    CHECK(native::native_mremap(r, at, step, 2 * step, false).status().code() == StatusCode::would_block);
    CHECK(map(at, step, 0x2010).value() == at && page().locked);
    CHECK(map(0, step, 0x2000).status().code() == StatusCode::would_block);
    CHECK(native::native_munmap(r, at, step));
    r.limits.other[8].current = 49 * step;
    CHECK(map(at, 49 * step, 0x102000, 0).value() == at);
    CHECK(page().locked && page().physical_address && !r.memory.unbacked_bytes());
    CHECK(native::native_munmap(r, at, 49 * step));
}

void check_memory_locks()
{
    Fixture fixture;
    auto& r = fixture.resources;
    r.personality = sched::UserPersonality::linux;
    constexpr usize step = hw::page_size;
    constexpr uptr at = hw::user_begin + 0x2000000;
    auto map = [&](uptr base, usize count, u32 protection = 3)
    { return native::native_mmap(r, base, count * step, protection, 0x100022, ~uptr{0}, 0); };
    auto page = [&](uptr addr) -> const auto& { return r.native_pages[native::record_at(r.native_pages, addr)]; };
    auto& limit = r.limits.other[8].current;
    CHECK(map(at, 3).value() == at && page(at).deferred);
    limit = 0;
    CHECK(native::native_mlock(r, at, 1, true).code() == StatusCode::permission);
    CHECK(native::native_mlockall(r, 2, false).code() == StatusCode::permission);
    CHECK(native::native_mlock(r, at, 1, true, true));
    CHECK(native::native_mlock(r, at, 1, false) && !page(at).locked);
    limit = 2 * step;
    CHECK(native::native_mlock(r, at + 1, step, true));
    CHECK(page(at).locked && page(at + step).locked && !page(at + step).deferred);
    CHECK(native::native_mlock(r, at, 2 * step, true));
    CHECK(native::native_mlock(r, at + step, 2 * step, true).code() == StatusCode::no_memory);
    CHECK(native::native_mlock(r, at + 2 * step, 2 * step, false).code() == StatusCode::no_memory);
    CHECK(native::native_mlockall(r, 3, false).code() == StatusCode::no_memory);
    CHECK(r.lock_future == sched::ProcessResources::LockFuture::none && !page(at + 2 * step).locked);
    CHECK(native::native_mlock(r, at, 1, false));
    mock::fail_update = true;
    CHECK(!native::native_mlock(r, at + 2 * step, step, true));
    mock::fail_update = false;
    CHECK(!page(at + 2 * step).locked && page(at + 2 * step).deferred && page(at + step).locked);
    CHECK(native::native_mlock(r, at + 2 * step, step, true, false, true));
    CHECK(page(at + 2 * step).locked && page(at + 2 * step).deferred);
    CHECK(
        native::resolve_user_fault(r, {hw::TrapKind::page_fault, 0, 0, at + 2 * step}, r.mm.translation_sequence.load())
    );
    CHECK(page(at + 2 * step).locked && page(at + 2 * step).physical_address);
    CHECK(native::native_mlockall(r, 0, false));
    CHECK(native::native_mlockall(r, 6, false));
    CHECK(map(at + 3 * step, 1) && page(at + 3 * step).deferred && page(at + 3 * step).locked);
    CHECK(native::native_mlockall(r, 2, false));
    CHECK(map(at + 4 * step, 1) && !page(at + 4 * step).deferred && page(at + 4 * step).locked);
    CHECK(map(at + 5 * step, 1).status().code() == StatusCode::would_block);
    CHECK(native::native_mlockall(r, 0, false));
    CHECK(map(at + 5 * step, 1) && !page(at + 5 * step).locked);
    limit = 8 * step;
    CHECK(native::native_mlockall(r, 3, false));
    for (const auto& p : r.native_pages)
    {
        CHECK(p.locked && p.physical_address && !p.deferred);
    }
    CHECK(native::native_munmap(r, at, 6 * step));
    CHECK(map(at, 6));
    CHECK(native::native_mlockall(r, 0, false));
    for (const auto& p : r.native_pages)
    {
        CHECK(!p.locked);
    }
    CHECK(native::native_munmap(r, at, 6 * step));
    CHECK(map(at, 50, 0) && r.memory.unbacked_bytes() == 50 * step);
    CHECK(native::native_mlock(r, at + step, step, true));
    CHECK(page(at + step).locked && !page(at + step).flags && page(at + step).physical_address);
    CHECK(r.memory.unbacked_bytes() == 49 * step);
    CHECK(native::native_munmap(r, at, 50 * step));
}

void check_linux_arena()
{
    Fixture fixture;
    auto& r = fixture.resources;
    r.personality = sched::UserPersonality::linux;
    constexpr usize page = hw::page_size, length = 256 * 1024 * 1024;
    const auto rebuilds = native::process_cost.map_rebuilds;
    auto reserve = native::native_mmap(r, 0, length, 0, 0x22, ~uptr{0}, 0);
    CHECK(native::process_cost.map_rebuilds == rebuilds);
    CHECK(reserve && r.native_pages.size() == 2 && !native::page_pool.reserved_count());
    const auto base = reserve.value(), middle = base + length / 2;
    CHECK(r.memory.unbacked_bytes() == length && !r.memory.allows_user_access(middle, page, memory::page_read));
    CHECK(native::native_msync(r, base, length, 4));
    CHECK(native::native_madvise(r, base, length, 15));
    auto clash = native::native_mmap(r, middle, page, 3, 0x100022, ~uptr{0}, 0);
    CHECK(!clash && clash.status().code() == StatusCode::already_exists);
    const auto hinted = fixture.map(page, middle);
    CHECK(hinted && (hinted.value() < base || hinted.value() >= base + length));
    CHECK(native::native_munmap(r, hinted.value(), page));
    r.limits.address_space.current = length + 2 * page;
    CHECK(fixture.map(page).status().code() == StatusCode::no_memory);
    mock::fail_update = true;
    CHECK(!native::native_mprotect(r, middle, page, 3));
    mock::fail_update = false;
    CHECK(r.memory.unbacked_bytes() == length && !native::page_pool.reserved_count());
    CHECK(native::native_mprotect(r, middle, page, 3));
    CHECK(native::native_mprotect(r, middle - page, 3 * page, 3));
    CHECK(r.native_pages.size() == 5 && native::page_pool.reserved_count() == 3);
    CHECK(native::native_mmap(r, base, page, 2, 0x32, ~uptr{0}, 0));
    CHECK(r.memory.unbacked_bytes() == length - 4 * page);
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, middle};
    CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
    CHECK(mock::page(r.native_space, middle));
    CHECK(native::native_madvise(r, base, length, 4) && !mock::page(r.native_space, middle));
    // A guard on a sparse PROT_NONE page must survive a surrounding mprotect
    // and stop a demand-zero batch started on the preceding page.
    const auto guard = middle + 2 * page;
    CHECK(native::native_madvise(r, guard, page, 102));
    CHECK(native::native_mprotect(r, guard - page, 3 * page, 3));
    trap.fault_address = guard - page;
    CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
    CHECK(!mock::page(r.native_space, guard));
    trap.fault_address = guard;
    CHECK(!native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
    CHECK(native::native_madvise(r, guard, page, 103));
    CHECK(native::resolve_user_fault(r, trap, r.mm.translation_sequence.load()));
    const auto before_unmap = native::process_cost.map_rebuilds;
    CHECK(native::native_munmap(r, base + page, page));
    CHECK(native::process_cost.map_rebuilds == before_unmap);
    CHECK(native::native_madvise(r, base, length, 0).code() == StatusCode::no_memory);
    CHECK(native::native_mmap(r, base + page, page, 3, 0x100022, ~uptr{0}, 0));
    CHECK(native::native_munmap(r, base, length));
    CHECK(!r.memory.unbacked_bytes() && !native::page_pool.reserved_count() && r.native_pages.size() == 2);

    r.limits.address_space.current = ~u64{0};
    auto first = fixture.map(page);
    auto gap = native::native_mmap(r, 0, length, 0, 0x22, ~uptr{0}, 0);
    CHECK(first && gap && gap.value() == first.value() + page);
    auto moved = native::native_mremap(r, first.value(), page, 2 * page, true);
    CHECK(moved && moved.value() >= gap.value() + length && r.memory.unbacked_bytes() == length);
    CHECK(native::native_munmap(r, gap.value(), length));
}

void check_madvise()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto mapped = fixture.map(hw::page_size);
    CHECK(mapped);
    const auto address = mapped.value();
    auto byte = [&]() -> unsigned char&
    { return *reinterpret_cast<unsigned char*>(mock::page(resources.native_space, address)->physical_address); };
    byte() = 77;
    for (const u32 advice : {3, 14, 15, 16, 17, 20, 21})
    {
        CHECK(native::native_madvise(resources, address, 1, advice) && byte() == 77);
    }
    CHECK(native::native_madvise(resources, address, 1, 99).code() == StatusCode::invalid_argument);
    CHECK(native::native_madvise(resources, address, 1, 8));
    hw::Trap reclaim{hw::TrapKind::page_fault, 0, 0, address};
    CHECK(native::resolve_user_fault(resources, reclaim, resources.mm.translation_sequence.load()) && !byte());
    byte() = 77;
    CHECK(!native::native_madvise(resources, address + 1, 1, 4) && byte() == 77);
    CHECK(native::native_madvise(resources, address, 1, 4));
    CHECK(!mock::page(resources.native_space, address) && native::page_pool.reserved_count() == 1);
    const auto allocations = native::page_pool.allocations();
    CHECK(native::native_madvise(resources, address, 1, 4) && native::page_pool.allocations() == allocations);
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, address};
    CHECK(native::resolve_user_fault(resources, trap, resources.mm.translation_sequence.load()) && !byte());
    byte() = 42;
    CHECK(native::native_madvise(resources, address, 1, 103) && byte() == 42);
    CHECK(native::native_madvise(resources, address, 1, 102));
    CHECK(!mock::page(resources.native_space, address));
    CHECK(native::native_madvise(resources, address, 1, 102));
    CHECK(native::native_mprotect(resources, address, hw::page_size, posix::prot_READ));
    CHECK(native::native_madvise(resources, address, 1, 4));
    auto fault = native::resolve_user_fault(resources, trap, resources.mm.translation_sequence.load());
    CHECK(!fault);
    CHECK(!native::populate_access(resources, address, 1, false));
    CHECK(native::native_madvise(resources, address, 1, 103));
    CHECK(native::resolve_user_fault(resources, trap, resources.mm.translation_sequence.load()) && !byte());
    CHECK(mock::page(resources.native_space, address)->flags == hw::page_read);
}

// mremap (desktop ABI): grow in place, move with the same frames, shrink,
// refusals that change nothing.
void check_mremap_anonymous()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto mapped = fixture.map(2 * hw::page_size);
    CHECK(mapped);
    const uptr address = mapped.value();
    const auto first = mock::page(resources.native_space, address)->physical_address;
    const auto second = mock::page(resources.native_space, address + hw::page_size)->physical_address;
    reinterpret_cast<unsigned char*>(first)[0] = 41;
    // Unaligned, unmapped and over-the-edge requests refuse without a change.
    CHECK(
        native::native_mremap(resources, address + 1, hw::page_size, 2 * hw::page_size, true).status().code()
        == StatusCode::invalid_argument
    );
    CHECK(
        native::native_mremap(resources, address, 3 * hw::page_size, 4 * hw::page_size, true).status().code()
        == StatusCode::fault
    );
    CHECK(resources.native_pages.size() == 4 && mock::used_frames() == 4);
    // In place: the pages after the mapping are free.
    auto grown = native::native_mremap(resources, address, 2 * hw::page_size, 4 * hw::page_size, false);
    CHECK(grown && grown.value() == address);
    CHECK(resources.native_pages.size() == 6 && mock::used_frames() == 4 && native::page_pool.reserved_count() == 2);
    hw::Trap trap{hw::TrapKind::page_fault, 0, 0, address + 2 * hw::page_size};
    CHECK(native::resolve_user_fault(resources, trap, resources.mm.translation_sequence.load()));
    CHECK(mock::used_frames() == 6);
    CHECK(mock::page(resources.native_space, address)->physical_address == first);
    CHECK(mock::page(resources.native_space, address + 3 * hw::page_size)->flags == 3);
    CHECK(
        reinterpret_cast<unsigned char*>(
            mock::page(resources.native_space, address + 3 * hw::page_size)->physical_address
        )[0]
        == 0
    );
    // A neighbour blocks growth in place: refused without may_move, moved with it.
    auto neighbour = fixture.map(hw::page_size, address + 4 * hw::page_size);
    CHECK(neighbour && neighbour.value() == address + 4 * hw::page_size);
    CHECK(
        native::native_mremap(resources, address, 4 * hw::page_size, 6 * hw::page_size, false).status().code()
        == StatusCode::no_memory
    );
    auto moved = native::native_mremap(resources, address, 4 * hw::page_size, 6 * hw::page_size, true);
    CHECK(moved && moved.value() != address);
    CHECK(mock::page(resources.native_space, address) == nullptr);
    CHECK(mock::page(resources.native_space, moved.value())->physical_address == first);
    CHECK(mock::page(resources.native_space, moved.value() + hw::page_size)->physical_address == second);
    CHECK(reinterpret_cast<unsigned char*>(first)[0] == 41);
    CHECK(!mock::page(resources.native_space, moved.value() + 5 * hw::page_size));
    CHECK(resources.native_pages.size() == 9 && mock::used_frames() == 7 && native::page_pool.reserved_count() == 2);
    CHECK(resources.memory.allows_user_access(moved.value(), 6 * hw::page_size, memory::page_write));
    // Shrink: the tail goes back.
    auto shrunk = native::native_mremap(resources, moved.value(), 6 * hw::page_size, hw::page_size, false);
    CHECK(shrunk && shrunk.value() == moved.value());
    CHECK(resources.native_pages.size() == 4 && mock::used_frames() == 4);
    CHECK(native::native_munmap(resources, moved.value(), hw::page_size));
    CHECK(native::native_munmap(resources, address + 4 * hw::page_size, hw::page_size));
}

// memfd (desktop ABI): byte sizes, resizing, unsealed shared mappings, growth
// of a mapped file and mremap over its pages, and the refused shrink.
void check_resizable_unsealed_shared_file()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    CHECK(native::shared_files.bind(native::page_pool));
    auto reserved = native::shared_files.reserve("wl_shm pool");
    CHECK(reserved);
    auto published = reserved.value().publish();
    CHECK(published);
    const auto file = published.value();
    CHECK(native::shared_files.resize(file, hw::page_size + 100));
    CHECK(
        native::shared_files.info(file).value().size == hw::page_size + 100
        && native::shared_files.info(file).value().pages == 2
    );
    // Unsealed: mapped as is; a length past the last page is refused.
    CHECK(
        native::
            native_mmap(resources, 0, 3 * hw::page_size, 3, posix::map_SHARED, 3, 0, nullptr, hw::page_size + 100, file)
                .status()
                .code()
        == StatusCode::invalid_argument
    );
    auto mapped = native::native_mmap(
        resources,
        0,
        hw::page_size + 100,
        3,
        posix::map_SHARED,
        3,
        0,
        nullptr,
        hw::page_size + 100,
        file
    );
    CHECK(mapped);
    const auto page0 = native::shared_files.page(file, 0).value();
    CHECK(mock::page(resources.native_space, mapped.value())->physical_address == page0.address);
    CHECK(native::shared_files.info(file).value().aliases == 2);
    // Growth keeps the mapped pages and their aliases.
    CHECK(native::shared_files.resize(file, 4 * hw::page_size));
    CHECK(native::shared_files.info(file).value().pages == 4 && native::shared_files.info(file).value().aliases == 2);
    CHECK(native::shared_files.page(file, 0).value().address == page0.address);
    auto grown = native::native_mremap(resources, mapped.value(), 2 * hw::page_size, 4 * hw::page_size, true);
    CHECK(grown);
    for (usize index = 0; index < 4; ++index)
    {
        const auto* page = mock::page(resources.native_space, grown.value() + index * hw::page_size);
        CHECK(page && page->physical_address == native::shared_files.page(file, index).value().address);
    }
    CHECK(native::shared_files.info(file).value().aliases == 4);
    // mremap past the file's pages is refused.
    CHECK(
        native::native_mremap(resources, grown.value(), 4 * hw::page_size, 5 * hw::page_size, true).status().code()
        == StatusCode::invalid_argument
    );
    // A shrink that would drop a mapped page is refused; within the mapped pages it zeroes the cut bytes.
    CHECK(native::shared_files.resize(file, hw::page_size).code() == StatusCode::busy);
    const std::array<std::byte, 8> bytes{
        std::byte{1},
        std::byte{2},
        std::byte{3},
        std::byte{4},
        std::byte{5},
        std::byte{6},
        std::byte{7},
        std::byte{8}
    };
    CHECK(native::shared_files.write(file, 3 * hw::page_size + 10, bytes).value() == bytes.size());
    CHECK(native::shared_files.resize(file, 3 * hw::page_size + 12));
    std::array<std::byte, 8> read{};
    CHECK(native::shared_files.read(file, 3 * hw::page_size + 10, read).value() == 2);
    CHECK(read[0] == std::byte{1} && read[1] == std::byte{2});
    CHECK(native::shared_files.resize(file, 4 * hw::page_size));
    CHECK(native::shared_files.read(file, 3 * hw::page_size + 10, read).value() == 8);
    CHECK(read[0] == std::byte{1} && read[1] == std::byte{2} && read[2] == std::byte{} && read[7] == std::byte{});
    // MAP_PRIVATE is a snapshot: private frames holding the file's bytes, no
    // alias, writable without the file's write check, apart from the file.
    auto snapshot = native::native_mmap(
        resources,
        0,
        4 * hw::page_size,
        3,
        posix::map_PRIVATE,
        3,
        0,
        nullptr,
        4 * hw::page_size,
        file
    );
    CHECK(snapshot);
    CHECK(native::shared_files.info(file).value().aliases == 4);
    for (usize index = 0; index < 4; ++index)
    {
        const auto* page = mock::page(resources.native_space, snapshot.value() + index * hw::page_size);
        CHECK(page && page->physical_address != native::shared_files.page(file, index).value().address);
    }
    const auto* copy = mock::page(resources.native_space, snapshot.value() + 3 * hw::page_size);
    CHECK(
        reinterpret_cast<const std::byte*>(copy->physical_address)[10] == std::byte{1}
        && reinterpret_cast<const std::byte*>(copy->physical_address)[11] == std::byte{2}
    );
    reinterpret_cast<std::byte*>(copy->physical_address)[10] = std::byte{0x55};
    CHECK(native::shared_files.read(file, 3 * hw::page_size + 10, read).value() == 8 && read[0] == std::byte{1});
    CHECK(native::native_munmap(resources, snapshot.value(), 4 * hw::page_size));
    CHECK(native::shared_files.info(file).value().aliases == 4);
    CHECK(native::native_munmap(resources, grown.value(), 4 * hw::page_size));
    CHECK(native::shared_files.info(file).value().aliases == 0);
    CHECK(native::shared_files.resize(file, 0));
    CHECK(native::shared_files.info(file).value().pages == 0);
    // Seals still bind: a grow seal refuses growth.
    CHECK(native::shared_files.add_seals(file, 4));
    CHECK(native::shared_files.resize(file, hw::page_size).code() == StatusCode::permission);
    CHECK(native::shared_files.release_description(file));
    CHECK(!native::shared_files.valid(file) && native::shared_files.ledger().files == 0);
}

void check_named_shared_file()
{
    Fixture fixture;
    auto& resources = fixture.resources;
    auto& files = native::shared_files;
    CHECK(files.bind(native::page_pool));
    auto storage = files.storage();
    auto named = storage.create(files, "data", 12, 34);
    CHECK(named);
    const auto file = named.value();
    constexpr usize size = 2 * hw::page_size;
    auto empty = native::native_mmap(resources, 0, size, 3, posix::map_SHARED, 3, 0, nullptr, 0, file, true);
    CHECK(empty && native::resolve_shm_fault(resources, empty.value()) == native::ModuleFaultResult::bus_error);
    CHECK(native::resize_shm(files, file, size));
    CHECK(native::resolve_shm_fault(resources, empty.value()) == native::ModuleFaultResult::resolved);
    CHECK(native::native_munmap(resources, empty.value(), size));
    auto map = [&](uptr flags, uptr protection, bool writable)
    { return native::native_mmap(resources, 0, size, protection, flags, 3, 0, nullptr, size, file, writable); };
    CHECK(map(posix::map_SHARED, 3, false).status().code() == StatusCode::denied);
    auto shared = map(posix::map_SHARED, 3, true);
    auto readonly = map(posix::map_SHARED, 1, false);
    CHECK(shared && readonly);
    CHECK(native::native_mprotect(resources, readonly.value(), size, 3).code() == StatusCode::denied);
    auto address = shared.value() + hw::page_size;
    auto* page = mock::page(resources.native_space, address);
    CHECK(
        page
        && page->physical_address
               == mock::page(resources.native_space, readonly.value() + hw::page_size)->physical_address
    );
    const auto original_frame = page->physical_address;
    reinterpret_cast<std::byte*>(original_frame)[0] = std::byte{88};
    auto snapshot = map(posix::map_PRIVATE, 3, false);
    CHECK(snapshot);
    auto* copy = mock::page(resources.native_space, snapshot.value() + hw::page_size);
    CHECK(
        copy && copy->physical_address != original_frame
        && *reinterpret_cast<std::byte*>(copy->physical_address) == std::byte{88}
    );
    mock::fail_update = true;
    CHECK(!native::resize_shm(files, file, 1));
    mock::fail_update = false;
    CHECK(files.info(file).value().size == size && mock::page(resources.native_space, address));
    *reinterpret_cast<std::byte*>(copy->physical_address) = std::byte{77};
    const auto pinned = files.page(file, 1).value();
    const auto private_address = snapshot.value() + hw::page_size;
    const auto users = mock::used_frames();
    auto unchanged = [&]
    {
        CHECK(files.info(file).value().size == size && files.info(file).value().aliases == 4);
        CHECK(mock::used_frames() == users && !native::quarantine_live.load());
        CHECK(hw::user_range(resources.native_space, address, 4, true));
        CHECK(mock::page(resources.native_space, address)->physical_address == original_frame);
        CHECK(hw::user_range(resources.native_space, private_address, 4, true));
        CHECK(
            *reinterpret_cast<std::byte*>(mock::page(resources.native_space, private_address)->physical_address)
            == std::byte{77}
        );
        CHECK(hw::user_range(resources.native_space, readonly.value() + hw::page_size, 4, false));
        CHECK(!hw::user_range(resources.native_space, readonly.value() + hw::page_size, 4, true));
    };
    const auto updates = mock::updates;
    CHECK(native::page_pool.pin(pinned));
    CHECK(native::resize_shm(files, file, 123).code() == StatusCode::busy);
    CHECK(mock::updates == updates);
    unchanged();
    CHECK(native::page_pool.unpin(pinned));
    // A waiter obtains its pin after preflight, before the final size check.
    mock::pin_on_update = pinned;
    CHECK(native::resize_shm(files, file, 123).code() == StatusCode::busy);
    unchanged();
    CHECK(native::page_pool.unpin(pinned));

    // Even a second backend refusal must leave the original private data recoverable.
    mock::pin_on_update = pinned;
    mock::refuse_restore = true;
    CHECK(native::resize_shm(files, file, 123).code() == StatusCode::busy);
    mock::fail_update = mock::refuse_restore = false;
    CHECK(native::page_pool.unpin(pinned));
    for (auto base : {shared.value(), readonly.value(), snapshot.value()})
    {
        const auto allocations = native::page_pool.allocations();
        CHECK(native::resolve_shm_fault(resources, base + hw::page_size) == native::ModuleFaultResult::resolved);
        CHECK(mock::changed == 1 && mock::removed == 1);
        if (base == snapshot.value())
        {
            CHECK(allocations == native::page_pool.allocations());
        }
    }
    unchanged();

    // The owner table visits the most recently registered space first.
    sched::ProcessResources peer;
    CHECK(native::allocate(peer.native_pages, hw::user_begin, hw::page_read));
    peer.native_space = native::create_page_space(peer.native_pages).value();
    CHECK(native::page_memory_map(peer.native_pages, peer.memory));
    const auto other = native::native_mmap(peer, 0, size, 3, posix::map_SHARED, 3, 0, nullptr, size, file, true);
    CHECK(other);
    mock::fail_update_root = resources.native_space.root;
    const auto before = mock::updates;
    CHECK(!native::resize_shm(files, file, 123));
    mock::fail_update_root = 0;
    CHECK(mock::updates == before + 2 && files.info(file).value().aliases == 6);
    CHECK(hw::user_range(peer.native_space, other.value() + hw::page_size, 4, true));
    CHECK(mock::page(peer.native_space, other.value() + hw::page_size)->physical_address == original_frame);
    native::release_address_space(peer);
    unchanged();

    native::NativePagePoolFaultProbe::exact_release(native::page_pool, pinned, 1);
    CHECK(!native::resize_shm(files, file, 123));
    unchanged();
    // A failed placeholder release must not stop the restored process.
    native::NativePagePoolFaultProbe::all_releases(native::page_pool, true);
    CHECK(!native::resize_shm(files, file, 123));
    native::NativePagePoolFaultProbe::all_releases(native::page_pool, false);
    CHECK(native::runtime_failure && native::quarantine_live.load() == 1);
    CHECK(hw::user_range(resources.native_space, address, 4, true));
    CHECK(native::retry_quarantined_retirement());
    unchanged();
    {
        // A shrink has slots of its own beside those of every other retirement.
        std::array<std::optional<native::ImageRetirementReservation>, native::space_quarantine_slots> held;
        for (auto& slot : held)
        {
            auto reserved = native::ImageRetirementReservation::reserve();
            CHECK(reserved);
            slot.emplace(std::move(reserved.value()));
        }
        CHECK(native::resize_shm(files, file, 123));
    }
    CHECK(!mock::page(resources.native_space, address) && mock::page(resources.native_space, shared.value()));
    CHECK(files.mount_usage().used == 1);
    CHECK(native::native_mprotect(resources, address, hw::page_size, 1));
    CHECK(!mock::page(resources.native_space, address));
    for (auto base : {shared.value(), readonly.value(), snapshot.value()})
    {
        CHECK(native::resolve_shm_fault(resources, base + hw::page_size + 12) == native::ModuleFaultResult::bus_error);
    }
    CHECK(native::resize_shm(files, file, size));
    CHECK(native::resolve_shm_fault(resources, address) == native::ModuleFaultResult::resolved);
    CHECK(mock::page(resources.native_space, address)->physical_address == files.page(file, 1).value().address);
    CHECK(mock::page(resources.native_space, address)->flags == hw::page_read);
    CHECK(native::native_mprotect(resources, address, hw::page_size, 3));
    CHECK(hw::user_range(resources.native_space, address, 4, true));
    CHECK(native::resolve_shm_fault(resources, private_address) == native::ModuleFaultResult::resolved);
    CHECK(
        *reinterpret_cast<std::byte*>(mock::page(resources.native_space, private_address)->physical_address)
        == std::byte{}
    );
    CHECK(*reinterpret_cast<std::byte*>(files.page(file, 1).value().address) == std::byte{});
    CHECK(files.release_description(file));
    CHECK(native::native_munmap(resources, shared.value(), size));
    CHECK(native::native_munmap(resources, readonly.value(), size));
    CHECK(files.valid(file));
    CHECK(native::native_munmap(resources, snapshot.value(), size));
    CHECK(!files.valid(file) && !files.mount_usage().used);
    const auto tail = storage.create(files, "tail", 12, 34).value();
    CHECK(native::resize_shm(files, tail, size));
    native::NativePagePoolFaultProbe::exact_release(native::page_pool, files.page(tail, 1).value(), 1);
    CHECK(native::resize_shm(files, tail, 123) && files.info(tail).value().size == 123);
    CHECK(files.mount_usage().used == 2 && files.retry_retirement() && files.mount_usage().used == 1);
    CHECK(files.release_description(tail));
    native::release_address_space(resources);
}

void check_large_revocation()
{
    // Two file pages, each well below the alias limit, fill 65536 virtual pages.
    constexpr usize frames = 4096, count = 65536;
    alignas(4096) static std::array<std::byte, frames * hw::page_size> backing;
    static memory::FrameMetadataStorage<frames> metadata;
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(backing.data()),
        backing.size(),
        memory::RegionType::usable
    };
    CHECK(native::native_frames.initialize({&region, 1}, hw::page_size, metadata.bytes));
    CHECK(
        native::page_pool
            .activate(native::native_frames, native::NativePagePool::Source::qualified_firmware, frames - 16)
    );
    auto& files = native::shared_files;
    CHECK(files.bind(native::page_pool));
    const auto file = files.storage().create(files, "many", 0, 0).value();
    CHECK(native::resize_shm(files, file, 2 * hw::page_size));
    sched::ProcessResources owner;
    auto& pages = owner.native_pages;
    CHECK(pages.reserve(native::page_pool, count, true) && files.retain_mapping(file, count));
    for (usize i = 0; i < count; ++i)
    {
        const auto frame = files.page(file, i % 2).value();
        CHECK(files.retain_alias(frame));
        hw::PageMapping page{hw::user_begin + i * hw::page_size, frame.address, hw::page_read};
        page.shm = native::shm_named | native::shm_shared;
        page.shm_slot = file.slot;
        page.shm_page = i % 2;
        CHECK(pages.push_back(page, frame));
    }
    owner.native_space = native::create_page_space(pages).value();
    CHECK(native::page_memory_map(pages, owner.memory) && native::remember_shm(owner));
    mock::fail_update = true;
    CHECK(native::resize_shm(files, file, 0).code() == StatusCode::no_memory);
    mock::fail_update = false;
    CHECK(mock::used_frames() == 2 && files.info(file).value().aliases == count);
    CHECK(native::resize_shm(files, file, 0));
    CHECK(!files.info(file).value().aliases && !files.mount_usage().used);
    CHECK(!pages[0].flags && !pages[count - 1].flags);
    CHECK(files.release_description(file));
    native::release_address_space(owner);
    CHECK(!native::page_pool.used_count() && !files.ledger().files);
    std::puts("PASS hosted 65536-page named revocation and rollback");
}

#ifdef OK_HOSTED_EXT4_MAPPINGS
#include "mapped_files_tests.hpp"
#else
#if defined(OK_MEMORY_PRESSURE) && defined(OK_NATIVE_COW_FORK)
#include "memory_pressure_checks.hpp"
#endif

int main(int argc, char** argv)
{
#if defined(OK_MEMORY_PRESSURE) && defined(OK_NATIVE_COW_FORK)
    if (argc > 1 && std::string_view{argv[1]} == "--pressure-credit")
    {
        constexpr usize frames = 16;
        alignas(4096) static std::array<std::byte, frames * hw::page_size> backing;
        static memory::FrameMetadataStorage<frames> metadata;
        const memory::MemoryRegion region{
            reinterpret_cast<uptr>(backing.data()),
            backing.size(),
            memory::RegionType::usable
        };
        CHECK(native::native_frames.initialize({&region, 1}, hw::page_size, metadata.bytes));
        auto& pool = native::page_pool;
        CHECK(pool.activate(native::native_frames, native::NativePagePool::Source::qualified_firmware));
        CHECK(pool.reserve_user(frames) && pool.cancel_user(1));
        CHECK(native::headroom() == 1);
        CHECK(pool.cancel_user(frames - 1) && native::headroom() == frames);
        return 0;
    }
    if (argc > 1 && std::string_view{argv[1]} == "--pressure-turn")
    {
        pressure_turn_checks();
        return 0;
    }
    if (argc > 1 && std::string_view{argv[1]} == "--pressure")
    {
        memory_pressure_checks();
        return 0;
    }
#endif
    if (argc > 1 && std::string_view{argv[1]} == "--large-revocation")
    {
        check_large_revocation();
        return 0;
    }

    if (argc > 1)
    {
        // A host-owned RAM array models already-qualified backing. Firmware
        // discovery and architecture mappings are covered separately in QEMU.
        alignas(4096) static std::array<std::byte, native::hosted_page_count * hw::page_size> backing;
        const memory::MemoryRegion region{
            reinterpret_cast<uptr>(backing.data()),
            backing.size(),
            memory::RegionType::usable
        };
        CHECK(native::native_frames.initialize({&region, 1}, hw::page_size, native::native_frame_metadata.bytes));
        CHECK(
            native::page_pool.activate(
                native::native_frames,
                native::NativePagePool::Source::qualified_firmware,
                native::kernel_reserve_pages
            )
        );
    }
    check_complete_runtime_purpose_budget();
    check_over_quota_mapping_publication();
    check_exact_alias_publication_above_data_page_quota();
    check_image_owner_move_and_destructor();
    check_exec_failed_old_retirement_skips_install();
    check_exec_failed_install_retains_replacement();
    check_exec_failed_old_shared_aliases_retire_once();
    check_exec_both_failed_tables_keep_distinct_tokens();
    check_image_partial_pin_failure_keeps_pending_owners();
    check_image_failed_owner_release_retries_once();
    check_image_retirement_capacity_preflight();
    check_shared_pressure_with_live_image_footprint();
    check_mapping_changes_keep_the_space();
    check_repeated_teardown_discharges_shared_alias_once();
    check_write_seal_requires_retired_table_pins();
    check_write_seal_mapping_refusals_are_read_only();
    check_alias_discharge_is_consumed_before_failed_base_retirement();
    check_partial_pin_retirement_preserves_failed_token();
    check_incomplete_quarantine_keeps_all_owner_edges();
    check_missing_and_stale_tokens_refuse_without_mutation();
    check_metadata_retry_after_owner_release();
    check_range_rollback_retains_unconsumed_owners();
    check_fixed_replacement_retains_only_failed_removed_owner();
    check_munmap_retains_only_failed_removed_owner();
    check_range_retirement_capacity_preflight_is_read_only();
    check_mmap_staging_builds_from_current_records();
    check_shared_file_write_request_uses_existing_rw_ptes();
    check_module_mapping_protection();
    check_noop_unmap_with_exhausted_metadata_quota();
    check_munmap_failure_is_atomic_at_metadata_quota();
    review_fixed_full_process_capacity();
    review_fixed_pool_failure_rollback();
    review_brk_prot_none_collision();
    check_private_file_mapping();
    check_short_private_file_mapping();
    check_linux_executable_and_eof_mappings();
    check_map_protect_unmap();
    check_validation_and_capacity();
    check_first_touch_work();
    check_demand_ranges();
    check_transaction_rollback();
    check_stack_growth();
    check_backend_and_metadata_limits();
    check_pool_failure_rolls_back_partial_allocation();
    check_fixed_replacement();
    check_program_break();
    check_areas_follow_the_records();
    check_linux_map_flags();
    check_memory_locks();
    check_linux_arena();
    check_madvise();
    check_mremap_anonymous();
    check_resizable_unsealed_shared_file();
    check_named_shared_file();
    check_exec_closes_module_mappings();
    check_mixed_ranges_change_together();
    check_fixed_map_keeps_modules_on_refusal();
    check_alias_slots();
#ifdef OK_NATIVE_COW_FORK
#ifdef OK_ARCH_TARGET_X86_64
    check_image_fault_turns();
    check_private_fault_turns();
#endif
    check_copy_on_write_fork();
    check_withheld_range_is_bounded();
    check_fault_resume_after_change();
#endif
    std::puts("PASS: native VM transaction tests (hosted backend model)");
}
#endif
