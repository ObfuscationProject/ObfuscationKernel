static unsigned compared;
#define OK_CAPTURE_BLOCK() ++compared
#define main frozen_continuation_main
#include "native_vfs_stat_continuation_tests.cpp"
#undef main
#include "../../src/user/native_shared_capture.hpp"

namespace ok::arch::execution
{
bool user_range(const AddressSpace&, uptr address, usize bytes, bool)
{
    return address >= user_begin && address < user_end && bytes <= user_end - address;
}

Status copy_from_user(const AddressSpace&, void*, uptr, usize)
{
    return Status::fault("this synthetic statx capture has no executable provider mapping");
}

// Decoded only for native-personality captures; these are Linux ones.
Syscall syscall(const UserFrame&)
{
    return {};
}
} // namespace ok::arch::execution

static_assert(!std::is_default_constructible_v<native::BackendCapture::Observation>);
static_assert(!std::is_copy_constructible_v<native::BackendCapture::Observation>);
static_assert(!std::is_move_assignable_v<native::BackendCapture::Observation>);
static usize shared_cases, capability_cases;

template <lu::Profile P>
void shared_statx()
{
    Fixture<P> f;
    using Origins = native::SyscallOriginTable<P>;
    auto origins = std::make_unique<Origins>(f.pool);
    CHECK(origins->prepare(f.thread()));
    native::SharedNativeCapture<P> capture(f.pool);
    f.thread().native_frame = f.frame();
    auto view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
    CHECK(view);
    const auto before = hosted_entries;
    compared = 0;
    auto* process = f.scheduler->find(f.pid);
    auto* thread = &f.thread();
    lu::ClassifiedCall<P> call{*lu::Codec<P>::syscall_number(lu::Operation::getpid)};
    CHECK(!capture.enter(*origins, *f.adapter, process, thread, view.value(), *f.scheduler, 1, &call));
    CHECK(hosted_entries == before && call.is(lu::Operation::getpid));
    const auto trap = capture.enter(*origins, *f.adapter, process, thread, view.value(), *f.scheduler, 0, &call);
    CHECK(trap && hosted_entries == before + 1);
    CHECK(call.is(lu::Operation::statx) && !call.restart() && !call.socket_family());
#if defined(OK_ENABLE_TEST_POINTS) || defined(OK_LOCK_DEBUG)
    CHECK(compared == (sizeof(hw::UserFrame::registers) + sizeof(hw::UserFrame::fp_state)) / (8 * sizeof(uptr)));
#else
    CHECK(compared == 0);
#endif
    CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
    f.thread().syscall_pending = true;
    CHECK(!origins->live(origins->identity(*f.scheduler->find(f.pid), f.thread())));
    Pause paused(*f.vfs, f.provider);
    bool complete = true;
    CHECK(f.begin(complete) == -11 && !complete && f.reads == 1);
    const auto pending = f.adapter->pending(f.pid, f.pid);
    CHECK(f.user_path.assign("/tmp/changed-after-shared-capture"));
    f.user_output += 128;
    paused.release();
    CHECK(f.adapter->drain(*f.scheduler, *f.vfs));
    complete = true;
    CHECK(f.resume(pending, complete) == 0 && complete && f.reads == 1 && f.copies == 1);
    CHECK(f.output_address == hw::user_begin + 1024 && hosted_entries == before + 1);
    ++shared_cases;
}

void capability_guards()
{
    using F = Fixture<lu::Profile::x86_64>;
    using Origins = native::SyscallOriginTable<lu::Profile::x86_64>;
    for (unsigned mode = 0; mode < 6; ++mode)
    {
        F f;
        auto origins = std::make_unique<Origins>(f.pool);
        CHECK(origins->prepare(f.thread()));
        f.thread().native_frame = f.frame();
        auto view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
        CHECK(view);
        auto origin_stage = origins->stage_capture(*f.scheduler->find(f.pid), f.thread(), view.value(), *f.scheduler);
        CHECK(origin_stage);
        auto vfs_stage = f.adapter->stage_capture(*f.scheduler->find(f.pid), f.thread(), view.value(), *f.scheduler);
        CHECK(vfs_stage);
        native::BackendCapture backend(f.pool);
        const auto before = hosted_entries;
        auto observation = backend.enter(*f.scheduler, *f.scheduler->find(f.pid), f.thread(), view.value());
        CHECK(observation);
        CHECK(hosted_entries == before + 1);
        if (mode == 0)
        {
            CHECK(!backend.enter(*f.scheduler, *f.scheduler->find(f.pid), f.thread(), view.value()));
            CHECK(hosted_entries == before + 1);
        }
        if (mode == 1)
        {
            CHECK(origins->observe(
                origin_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
            CHECK(!origins->observe(
                origin_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
            CHECK(!native::BackendCapture::claim(
                observation.value(),
                native::BackendCapture::Observer::restart_origin,
                *f.scheduler,
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value()
            ));
        }
        if (mode == 2)
        {
            auto moved = std::move(observation.value());
            CHECK(observation.value().sequence() == 0);
            CHECK(!f.adapter->observe(
                vfs_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
            CHECK(f.adapter->observe(
                vfs_stage.value(),
                moved,
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
        }
        if (mode == 3)
        {
            ++f.thread().native_frame.fp_state[13];
            CHECK(!f.adapter->observe(
                vfs_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
            --f.thread().native_frame.fp_state[13];
            CHECK(f.adapter->observe(
                vfs_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                f.thread(),
                view.value(),
                *f.scheduler
            ));
        }
        if (mode == 4)
        {
            auto copied = f.thread();
            CHECK(!f.adapter->observe(
                vfs_stage.value(),
                observation.value(),
                *f.scheduler->find(f.pid),
                copied,
                view.value(),
                *f.scheduler
            ));
        }
        CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
        CHECK(!native::BackendCapture::claim(
            observation.value(),
            native::BackendCapture::Observer::vfs_continuation,
            *f.scheduler,
            *f.scheduler->find(f.pid),
            f.thread(),
            view.value()
        ));
        ++capability_cases;
    }
    {
        F f;
        native::BackendCapture backend(f.pool);
        auto view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
        CHECK(view);
        mock::invalid_stack = true;
        const auto before = hosted_entries;
        CHECK(!backend.enter(*f.scheduler, *f.scheduler->find(f.pid), f.thread(), view.value()));
        mock::invalid_stack = false;
        CHECK(!backend.enter(*f.scheduler, *f.scheduler->find(f.pid), f.thread(), view.value()));
        CHECK(hosted_entries == before + 1);
        CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
        ++capability_cases;
    }
}

// A sibling that replaces the address space while an entry is between its
// window and the backend's lookup marks the entered space retiring, and the
// backend refuses it (spec 4.11). The capture reports would_block, so the step
// retries in the new space; an unrelated refusal stays fatal.
static sched::ProcessResources* replaced_resources{};
static usize replaced_spaces{};
static bool entry_succeeds{};

static Result<hw::Trap> replacing_entry(
    hw::AddressSpace& space,
    hw::UserFrame& frame,
    const hw::KernelEntryStackView& view,
    memory::KernelEntryStackHandle,
    u64,
    u64
)
{
    if (entry_succeeds)
    {
        return hw::enter_owned(space, frame, view);
    }
    if (replaced_resources)
    {
        const sched::AddressSpaceGate::Hold hold{replaced_resources->mm};
        auto replacement = space;
        replacement.root += hw::page_size;
        ++replacement.generation;
        sched::publish_native_space(*replaced_resources, replacement);
    }
    return Status::not_initialized("native address space is unavailable");
}

void replaced_space_retries()
{
    using F = Fixture<lu::Profile::x86_64>;
    for (const bool replace : {true, false})
    {
        F f;
        native::BackendCapture backend(f.pool, replacing_entry);
        auto& process = *f.scheduler->find(f.pid);
        const auto original = process.resources().native_space;
        replaced_resources = replace ? &process.resources() : nullptr;
        auto view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
        CHECK(view);
        const auto trap = backend.enter(*f.scheduler, process, f.thread(), view.value());
        CHECK(!trap);
        CHECK(trap.status().code() == (replace ? StatusCode::would_block : StatusCode::not_initialized));
        CHECK(replace != (process.resources().native_space.generation == original.generation));
        CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
        replaced_resources = nullptr;
        if (!replace)
        {
            continue;
        }
        // The retry at the next dispatch: a new activation enters the new space.
        entry_succeeds = true;
        view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
        CHECK(view);
        const auto retried = backend.enter(*f.scheduler, process, f.thread(), view.value());
        CHECK(retried && retried.value().space().generation == original.generation + 1);
        CHECK(retried.value().trap().kind == hw::TrapKind::syscall);
        CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
        entry_succeeds = false;
        ++replaced_spaces;
    }
}

// The backend missed the leaf before a sibling finished replacing it.
void replaced_code_retries()
{
    alignas(hw::page_size) static std::array<std::byte, hw::page_size> bytes{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<2048> metadata;
    static native::NativePagePool pool;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(bytes.data()), bytes.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, hw::page_size, metadata.bytes));
    CHECK(pool.activate(frames, native::NativePagePool::Source::linker_reserved, 1));

    static sched::ProcessResources* resources;
    static bool changed;
    static Status refusal;
    auto miss =
        [](hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&, memory::KernelEntryStackHandle, u64, u64)
        -> Result<hw::Trap>
    {
        if (changed)
        {
            const sched::AddressSpaceGate::Hold hold(resources->mm);
            resources->mm.translations_changed();
        }
        return refusal;
    };
    for (const auto error : {Status::not_found(), Status::fault(), Status::invalid_argument()})
    {
        // Bits: the page is executable, and it belongs to a shared file.
        for (const u32 page : {3U, 2U, 1U, 0U})
        {
            const bool executable = page & 1, shared = page & 2;
            Fixture<lu::Profile::x86_64> f;
            auto& process = *f.scheduler->find(f.pid);
            resources = &process.resources();
            CHECK(resources->native_pages.bind(pool));
            const u8 flags = executable ? hw::page_read | hw::page_execute : hw::page_read;
            CHECK(resources->native_pages.push_back({hw::user_begin, 0x2000, flags}));
            resources->native_pages[0].shm = shared ? 8 : 0;
            f.thread().native_frame.pc = hw::user_begin + 32;
            native::BackendCapture backend(f.pool, miss);
            refusal = error;
            for (const bool update : {true, false})
            {
                changed = update;
                auto view = f.pool.activate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0);
                CHECK(view);
                auto result = backend.enter(*f.scheduler, process, f.thread(), view.value());
                const bool missing = shared || error.code() == StatusCode::not_found;
                const auto expected = !missing                 ? error.code()
                                      : (update && executable) ? StatusCode::would_block
                                                               : StatusCode::not_found;
                CHECK(!result && result.status().code() == expected);
                CHECK(f.thread().native_frame.pc == hw::user_begin + 32);
                CHECK(f.pool.deactivate_entry(f.thread().entry_stack, {f.pid, f.pid}, 0));
            }
            resources->native_pages[0].shm = 0;
            CHECK(resources->native_pages.clear());
        }
    }
}

void frame_comparison()
{
    using Capture = native::BackendCapture;
    const Capture::Frame original{};
    auto changed = original;
    compared = 0;
    CHECK(Capture::same_frame(original, changed));
    CHECK(compared == (sizeof(original.registers) + sizeof(original.fp_state)) / (8 * sizeof(uptr)));
    const auto test = [&](auto& bank)
    {
        for (auto& value : bank)
        {
            ++value;
            CHECK(!Capture::same_frame(original, changed));
            --value;
        }
    };
    test(changed.registers);
    test(changed.fp_state);
}

int main()
{
    frame_comparison();
    shared_statx<lu::Profile::i386>();
    shared_statx<lu::Profile::x86_64>();
    shared_statx<lu::Profile::aarch64>();
    shared_statx<lu::Profile::arm32>();
    shared_statx<lu::Profile::rv64>();
    shared_statx<lu::Profile::rv32>();
    shared_statx<lu::Profile::loongarch64>();
    shared_statx<lu::Profile::mips>();
    shared_statx<lu::Profile::mips64>();
    shared_statx<lu::Profile::ppc>();
    capability_guards();
    replaced_space_retries();
    replaced_code_retries();
    std::printf(
        "PASS shared owned capture checks=%zu profiles=%zu capability_guards=%zu replaced_spaces=%zu "
        "hosted_backend_entries=%zu duplicate_backend_calls=0 guest=0 signal_statx_restart=0\n",
        checks,
        shared_cases,
        capability_cases,
        replaced_spaces,
        hosted_entries
    );
}
