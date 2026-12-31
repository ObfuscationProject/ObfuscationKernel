// Typed origin authority model with real scheduler/entry pool; no native execution.
#include "../../src/user/native_syscall_origin.hpp"
#include "native_restart_model_syscall.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
using namespace ok;
namespace hw = arch::execution;
namespace native = user::native;
namespace lu = abi::linux_user;
using Profile = lu::Profile;
static usize checks{}, copies{};
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FUTEX_ORIGIN_FAIL line=%d checks=%zu\n", __LINE__, checks);                          \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)
static constexpr uptr site = hw::user_begin + 4096, word = hw::user_begin + 128;
static Profile selected;
static hw::Trap observed;
alignas(4096) static std::array<std::byte, memory::KernelEntryStackPool::arena_bytes> arena;

bool hw::user_range(const AddressSpace&, uptr address, usize size, bool)
{
    return address == site && size <= 4;
}

Status hw::copy_from_user(const AddressSpace&, void* out, uptr address, usize size)
{
    ++copies;
    CHECK(address == site && size <= 4);
    std::array<u8, 4> opcode{};
    switch (selected)
    {
        case Profile::i386:
            opcode = {0xcd, 0x80};
            break;
        case Profile::x86_64:
            opcode = {0x0f, 0x05};
            break;
        case Profile::aarch64:
            opcode = {1, 0, 0, 0xd4};
            break;
        case Profile::arm32:
            opcode = {0, 0, 0, 0xef};
            break;
        case Profile::rv32:
        case Profile::rv64:
            opcode = {0x73, 0, 0, 0};
            break;
        case Profile::loongarch64:
            opcode = {0, 0, 0x2b, 0};
            break;
        case Profile::mips:
        case Profile::mips64:
            opcode = {0, 0, 0, 12};
            break;
        case Profile::ppc:
            opcode = {0x44, 0, 0, 2};
            break;
        default:
            std::abort();
    }
    std::memcpy(out, opcode.data(), size);
    return Status::success();
}

Result<hw::Trap> hw::enter_owned(AddressSpace&, UserFrame&, const KernelEntryStackView& view)
{
    auto trap = observed;
    trap.kernel_stack_pointer = view.lower();
    return trap;
}

template <Profile P>
hw::UserFrame frame(u64 number, u32 operation, bool timed)
{
    hw::UserFrame f{};
    f.pc = site + 4;
    f.sp = hw::user_begin + 0x9000;
    std::array<usize, 4> slots{};
    usize nr{};
    if constexpr (P == Profile::x86_64)
    {
        nr = 14;
        slots = {9, 10, 11, 5};
        f.pc = site + 2;
        observed = {hw::TrapKind::syscall, 256};
    }
    else if constexpr (P == Profile::i386)
    {
        nr = 7;
        slots = {4, 6, 5, 1};
        f.pc = site + 2;
        observed = {hw::TrapKind::syscall, 128};
    }
    else if constexpr (P == Profile::aarch64)
    {
        nr = 8;
        slots = {0, 1, 2, 3};
        observed = {hw::TrapKind::syscall, 0x15, 0x56000000};
    }
    else if constexpr (P == Profile::arm32)
    {
        nr = 7;
        slots = {0, 1, 2, 3};
        f.flags = 0x10;
        f.registers[15] = f.pc;
        observed = {hw::TrapKind::syscall, 2};
    }
    else if constexpr (P == Profile::rv32 || P == Profile::rv64)
    {
        nr = 17;
        slots = {10, 11, 12, 13};
        observed = {hw::TrapKind::syscall, 8, 8};
    }
    else if constexpr (P == Profile::loongarch64)
    {
        nr = 11;
        slots = {4, 5, 6, 7};
        observed = {hw::TrapKind::syscall, 11};
    }
    else if constexpr (P == Profile::mips || P == Profile::mips64)
    {
        nr = 2;
        slots = {4, 5, 6, 7};
        observed = {hw::TrapKind::syscall, 8, 32};
        if constexpr (P == Profile::mips)
        {
            f.sp = 0;
        }
    }
    else
    {
        nr = 0;
        slots = {3, 4, 5, 6};
        observed = {hw::TrapKind::syscall, 8};
    }
    if constexpr (P != Profile::mips)
    {
        constexpr usize mask_slot = P == Profile::i386     ? 2
                                    : P == Profile::x86_64 ? 6
                                                           : lu::Codec<P>::profile.argument_registers[5];
        f.registers[mask_slot] = 0xffffffffU;
    }
    f.registers[nr] = number;
    const std::array<u64, 4> args{word, operation, 7, timed ? word + 16 : 0};
    for (usize i = 0; i < 4; ++i)
    {
        f.registers[slots[i]] = args[i];
    }
    if constexpr (lu::Codec<P>::profile.word_bytes == 8)
    {
        f.registers[slots[1]] |= u64{1} << 32;
        f.registers[slots[2]] |= u64{1} << 32;
    }
    return f;
}

template <Profile P>
struct Fixture
{
    using Origin = native::SyscallOriginTable<P>;
    memory::KernelEntryStackPool pool;
    Origin origins{pool};
    alignas(4096) std::array<std::byte, 4096> mapping_arena{};
    memory::FrameAllocator mapping_frames;
    memory::FrameMetadataStorage<2048> mapping_frames_metadata;
    native::NativePagePool mapping_pool;
    sched::Scheduler scheduler;
    sched::ProcessControlBlock* process{};

    Fixture()
    {
        CHECK(pool.activate(arena));
        auto made = scheduler.create_user_process("futex-origin", {});
        CHECK(made);
        process = scheduler.find(made.value());
        auto& t = thread();
        t.native_active = true;
        auto lease = pool.reserve({process->pid(), t.tid});
        CHECK(lease);
        t.entry_stack = lease.value();
        process->resources().personality = sched::UserPersonality::linux;
        process->resources().native_space = {0x1000, 1, 1};
        const memory::MemoryRegion mapping_region{
            reinterpret_cast<uptr>(mapping_arena.data()),
            mapping_arena.size(),
            memory::RegionType::usable
        };
        CHECK(mapping_frames.initialize({&mapping_region, 1}, 4096, mapping_frames_metadata.bytes));
        CHECK(mapping_pool.activate(mapping_frames, native::NativePagePool::Source::linker_reserved, 1));
        CHECK(process->resources().native_pages.bind(mapping_pool));
        CHECK(process->resources().native_pages.push_back({site, 0x2000, hw::page_read | hw::page_execute}));
        CHECK(origins.prepare(t));
    }

    auto& thread()
    {
        return process->leader();
    }

    ~Fixture()
    {
        origins.retire(thread());
        CHECK(pool.release(thread().entry_stack, {process->pid(), thread().tid}));
    }

    auto capture(u64 number, u32 operation, bool timed)
    {
        selected = P;
        auto& t = thread();
        CHECK(scheduler.set_runnable(process->pid()));
        CHECK(scheduler.activate_thread(process->pid(), t.tid));
        t.syscall_pending = false;
        t.native_frame = frame<P>(number, operation, timed);
        const auto before = copies;
        auto active = pool.activate_entry(t.entry_stack, {process->pid(), t.tid}, 0);
        CHECK(active);
        CHECK(origins.enter(*process, t, active.value(), scheduler));
        CHECK(pool.deactivate_entry(t.entry_stack, {process->pid(), t.tid}, 0));
        // The opcode is read only for a call that gets restart authority.
        const auto captured = origins.identity(*process, t);
        CHECK(copies == before + (captured.capture ? 1 : 0));
        return captured;
    }
};

template <Profile P>
void run()
{
    using F = Fixture<P>;
    using Origin = typename F::Origin;
    for (auto operation : {0U, 128U, 9U, 137U, 265U, 393U})
    {
        for (bool timed : {false, true})
        {
            for (auto call : {lu::Operation::futex, lu::Operation::futex_time64})
            {
                const auto number = lu::Codec<P>::syscall_number(call);
                if (!number)
                {
                    continue;
                }
                auto f = std::make_unique<F>();
                auto& t = f->thread();
                auto id = f->capture(*number, operation, timed);
                CHECK(id.capture);
                auto ticket = t.wait_registration.arm(f->process->pid(), t.tid);
                CHECK(ticket);
                t.syscall_pending = true;
                t.state = sched::ProcessState::blocked;
                t.wait_reason = sched::ThreadWaitReason::futex;
                t.wait_key = word;
                typename Origin::FutexBinding binding{
                    {&f->origins, 1, 1, 1},
                    ticket.value(),
                    word,
                    operation,
                    7,
                    *number,
                    timed ? word + 16 : 0,
                    timed ? 1000u : 0u,
                    timed ? 1u : 0u
                };
                auto changed = binding;
                ++changed.expected;
                CHECK(!f->origins.bind(id, t.native_frame, changed));
                CHECK(f->origins.bind(id, t.native_frame, binding));
                CHECK(f->origins.validate_bound(id, t.native_frame, binding));
                CHECK(!f->origins.validate_bound(id, t.native_frame, typename Origin::PipeBinding{}));
                for (unsigned field = 0; field < 11; ++field)
                {
                    changed = binding;
                    switch (field)
                    {
                        case 0:
                            ++changed.address;
                            break;
                        case 1:
                            changed.operation ^= 128;
                            break;
                        case 2:
                            ++changed.expected;
                            break;
                        case 3:
                            ++changed.syscall;
                            break;
                        case 4:
                            ++changed.timeout_address;
                            break;
                        case 5:
                            ++changed.deadline;
                            break;
                        case 6:
                            ++changed.deadline_generation;
                            break;
                        case 7:
                            ++changed.ticket.generation;
                            break;
                        case 8:
                            ++changed.object.generation;
                            break;
                        case 9:
                            changed.mask ^= 1;
                            break;
                        default:
                            changed.object.pool = nullptr;
                    }
                    CHECK(!f->origins.validate_bound(id, t.native_frame, changed));
                }
                auto permit = f->origins.prepare_restart(id, t.native_frame, binding);
                CHECK(permit.ok() == !timed);
                if (!timed)
                {
                    CHECK(permit.value().plan().frame.pc == site);
                    CHECK(f->origins.consume_restart(permit.value(), id, t.native_frame, binding));
                    CHECK(!f->origins.consume_restart(permit.value(), id, t.native_frame, binding));
                }
                else
                {
                    CHECK(f->origins.validate_bound(id, t.native_frame, binding));
                    auto view = f->pool.activate_entry(t.entry_stack, {f->process->pid(), t.tid}, 0);
                    CHECK(view);
                    CHECK(f->pool.deactivate_entry(t.entry_stack, {f->process->pid(), t.tid}, 0));
                    CHECK(!f->origins.validate_bound(id, t.native_frame, binding));
                }
            }
        }
    }
    {
        auto f = std::make_unique<F>();
        auto id = f->capture(*lu::Codec<P>::syscall_number(lu::Operation::futex), 128, false);
        auto& t = f->thread();
        auto ticket = t.wait_registration.arm(f->process->pid(), t.tid);
        CHECK(ticket);
        t.syscall_pending = true;
        t.state = sched::ProcessState::blocked;
        t.wait_reason = sched::ThreadWaitReason::futex;
        t.wait_key = word;
        typename Origin::FutexBinding binding{
            {&f->origins, 1, 1, 1},
            ticket.value(),
            word,
            128,
            7,
            *lu::Codec<P>::syscall_number(lu::Operation::futex),
            0,
            0,
            0
        };
        CHECK(f->origins.bind(id, t.native_frame, binding));
        CHECK(t.wait_registration.complete(ticket.value(), sched::WaitCompletion::ready));
        CHECK(!f->origins.validate_bound(id, t.native_frame, binding));
        CHECK(!f->origins.prepare_restart(id, t.native_frame, binding));
    }
    // A shared wake or deadline may precede the first bind.
    for (auto cause : {sched::WaitCompletion::ready, sched::WaitCompletion::timeout})
    {
        auto f = std::make_unique<F>();
        const bool timed = cause == sched::WaitCompletion::timeout;
        const auto number = *lu::Codec<P>::syscall_number(lu::Operation::futex);
        const auto id = f->capture(number, 0, timed);
        auto& t = f->thread();
        t.syscall_pending = true;
        const auto ticket = f->scheduler.register_current_wait(sched::ThreadWaitReason::futex, word);
        CHECK(ticket && f->scheduler.complete_wait(ticket.value(), cause));
        typename Origin::FutexBinding binding{
            {&f->origins, 1, 1, 1},
            ticket.value(),
            word,
            0,
            7,
            number,
            timed ? word + 16 : 0,
            timed ? 1000u : 0u,
            timed ? 1u : 0u
        };
        CHECK(f->origins.bind(id, t.native_frame, binding));
        CHECK(f->origins.validate_completed_futex(id, t.native_frame, binding));
        CHECK(!f->origins.validate_bound(id, t.native_frame, binding));
        CHECK(!f->origins.prepare_restart(id, t.native_frame, binding));
    }
    for (u32 unsupported : {1u, 129u, 3u, 10u, 138u, 256u, 394u})
    {
        auto f = std::make_unique<F>();
        CHECK(!f->capture(*lu::Codec<P>::syscall_number(lu::Operation::futex), unsupported, false).capture);
    }
}

int main()
{
    run<Profile::i386>();
    run<Profile::x86_64>();
    run<Profile::aarch64>();
    run<Profile::arm32>();
    run<Profile::rv64>();
    run<Profile::rv32>();
    run<Profile::loongarch64>();
    run<Profile::mips>();
    run<Profile::mips64>();
    run<Profile::ppc>();
    std::printf("FUTEX_ORIGIN_PASS profiles=10 checks=%zu hosted=1 native=0\n", checks);
}
