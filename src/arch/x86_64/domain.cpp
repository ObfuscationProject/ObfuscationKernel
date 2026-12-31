#include "../../domain/boot.hpp"
#include "../../domain/runtime.hpp"
#include "../../interrupt/pic8259.hpp"
#include "../x86_common/timer.hpp"
#include "cpu_local.hpp"
#include "domain_memory.hpp"
#include "ok/arch/pci_config.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/rcu_state.hpp"

namespace ok::arch::execution
{
bool domain_interrupt(uptr vector);
} // namespace ok::arch::execution

namespace ok::domain::x86
{
namespace
{
#include "fixture.inc"

using Io = interrupt::X86PortIo;
using Pic = interrupt::Pic8259<Io>;
using arch::execution::x86::TaskState;

struct [[gnu::packed]] Pointer
{
    u16 limit;
    uptr base;
};

struct Gate
{
    u16 low, selector;
    u8 ist, flags;
    u16 middle;
    u32 high, reserved;
};

struct Frame
{
    u64 regs[15], vector, error, pc, cs, flags, sp, ss;
};

struct alignas(LL_PAGE) TrapStack
{
    u8 space[LL_PAGE - sizeof(Frame)];
    Frame frame;
};

struct alignas(LL_PAGE) Tables
{
    u64 gdt[7];
    TaskState tss;
};

struct Context
{
    u8 native[560];
    u8 fp[512];
    u64 fs, gs, alternate, root, frame;
};

static_assert(sizeof(Frame) == 176 && offsetof(Frame, pc) == 136 && sizeof(TrapStack) == LL_PAGE);
static_assert(sizeof(Gate) == 16 && offsetof(Context, root) == 1096 && offsetof(Context, frame) == 1104);

extern "C"
{
    alignas(LL_PAGE) u64 ok_domain_root[512]{};
    // Which continuation the next trap goes back to.
    Context* ok_domain_context{};
    void ok_domain_enter(Frame*, uptr, const Pointer*, Context*);
    extern u8 ok_domain_code_end[], ok_domain_park[], ok_domain_park_end[];
    extern uptr ok_domain_vectors[101];
    [[noreturn]] void ok_x86_fatal_trap(uptr, uptr, uptr);
}

constinit Storage storage{};
constinit Tables tables{};
alignas(LL_PAGE) constinit Gate gates[256]{};
constinit TrapStack emergency{};

// What the CPU needs to run one worker. The block probe borrows the first.
struct Room
{
    TrapStack traps{};
    alignas(16) Context context{};
    Translation<> translation{};
};

constinit std::array<Room, places> rooms{};

void prime_guard(Storage& s)
{
    static constinit Table pdpt{}, dir{}, leaf{};
    auto* root = table(ok_domain_root[0]);
    const uptr guard = LL_STACK_BASE - 8;
    leaf.entries[(guard >> 12) & 511] = arch::physical_address(&s.arena[0]) | rw | 0x100;
    dir.entries[0] = arch::physical_address(&leaf) | 3;
    pdpt.entries[1] = arch::physical_address(&dir) | 3;
    root->entries[0] = arch::physical_address(&pdpt) | 3;
    // The guarded-stack trial must displace a global writable translation.
    asm volatile("mov (%0),%%rax" ::"r"(guard) : "rax", "memory");
    root->entries[0] = 0;
}

void install_tables(const TrapStack& traps)
{
    tables.gdt[1] = 0x00af9b000000ffff;
    tables.gdt[2] = 0x00cf93000000ffff;
    const auto tss = reinterpret_cast<uptr>(&tables.tss);
    tables.gdt[5] =
        (sizeof(TaskState) - 1) | ((tss & 0xffffff) << 16) | (u64{0x89} << 40) | (((tss >> 24) & 255) << 56);
    tables.gdt[6] = tss >> 32;
    tables.tss.ist[0] = reinterpret_cast<uptr>(&traps) + sizeof(traps);
    tables.tss.ist[1] = reinterpret_cast<uptr>(&emergency) + sizeof(emergency);
    for (usize i = 0; i < 256; ++i)
    {
        const uptr p = ok_domain_vectors
            [i < 96     ? i
             : i == 129 ? 96
             : i == 239 ? 97
             : i == 240 ? 98
             : i == 255 ? 99
                        : 100];
        const u8 stack =
            i == 2 || i == 8 || i == 18 || (i >= 96 && i != 129 && i != 239 && i != 240 && i != 255) ? 2 : 1;
        gates[i] = {static_cast<u16>(p), 8, stack, 0x8e, static_cast<u16>(p >> 16), static_cast<u32>(p >> 32), 0};
    }
    const Pointer gdtr{sizeof(tables.gdt) - 1, reinterpret_cast<uptr>(&tables.gdt)};
    asm volatile("lgdt %0; mov $0x28,%%ax; ltr %%ax" ::"m"(gdtr) : "rax", "memory");
}

void restore_tables()
{
    auto& cpu = arch::execution::x86::ok_x86_cpu_locals[0];
    const Pointer gdtr{sizeof(cpu.gdt) - 1, reinterpret_cast<uptr>(&cpu.gdt)};
    cpu.gdt[5] &= ~(u64{2} << 40);
    asm volatile("lgdt %0; mov $0x28,%%ax; ltr %%ax" ::"m"(gdtr) : "rax", "memory");
}

template <class Backing>
bool publish_tables(Room& room, Backing& s)
{
    auto& translation = room.translation;
    const auto code = reinterpret_cast<uptr>(ok_domain_enter);
    if (reinterpret_cast<uptr>(ok_domain_code_end) != code + LL_PAGE || !translation.initialize(ok_domain_root[0], s)
        || !translation.share(code, rx) || !translation.share(reinterpret_cast<uptr>(ok_domain_root), ro)
        || !translation.share(reinterpret_cast<uptr>(&tables), ro)
        || !translation.share(reinterpret_cast<uptr>(gates), ro)
        || !translation.share(reinterpret_cast<uptr>(&room.traps), rw)
        || !translation.share(reinterpret_cast<uptr>(&emergency), rw))
    {
        return false;
    }
    if constexpr (std::same_as<Backing, Storage>)
    {
        if (s.wire.header.scenario == 2)
        {
            prime_guard(s);
        }
    }
    flush();
    return true;
}

class Board
{
public:
    explicit Board(u8 slot = LL_SLOT)
        : slot_(slot)
    {
    }

    bool publish(Storage& s)
    {
        return publish_tables(rooms[0], s);
    }

    void permissions(u32 pages, bool pinned, bool writing)
    {
        rooms[0].translation.permissions(pages, pinned, writing);
    }

    bool retire()
    {
        return rooms[0].translation.retire();
    }

    u32 config(u32 reg) const
    {
        return arch::pci_config_read({slot_, 0}, static_cast<u16>(reg));
    }

    void configure(u32 reg, u32 value)
    {
        arch::pci_config_write({slot_, 0}, static_cast<u16>(reg), value);
    }

    bool reserve(u8 line)
    {
        if (!exclusive(line))
        {
            return false;
        }
        return borrow_pic(line);
    }

    bool exclusive(u8 line)
    {
        for (u8 slot = 0; slot < 32; ++slot)
        {
            for (u8 function = 0; function < 8; ++function)
            {
                const arch::PciFunction pci{slot, function};
                if (arch::pci_config_read(pci, 0) == ~0u || (slot == slot_ && !function))
                {
                    continue;
                }
                const auto pin = arch::pci_config_read(pci, 0x3c);
                if (slot == slot_ || ((pin & 0xff00) && (pin & 255) == line))
                {
                    return false;
                }
            }
        }
        return true;
    }

    bool borrow_pic(u8 line)
    {
        irq = line;
        master_ = Io::in(0x21);
        slave_ = Io::in(0xa1);
        elcr_ = Io::in(0x4d1);
        if (!pic.initialize() || !pic.configure(line, interrupt::IrqTrigger::level)
            || !(Io::in(0x4d1) & (1u << (line - 8))))
        {
            release();
            return false;
        }
        return true;
    }

    // The fixture owns 00:06.0 from firmware handoff to first native probe.
    bool firmware_owner() const
    {
        return true;
    }

    bool confined() const
    {
        return false;
    }

    bool map(u64 base)
    {
        return rooms[0].translation.map(base);
    }

    void release()
    {
        // Reinitializing the masked pair discards any old IRR/ISR ownership.
        static_cast<void>(pic.initialize());
        Io::out(0x4d1, elcr_);
        Io::out(0x21, master_);
        Io::out(0xa1, slave_);
    }

    void mask()
    {
        static_cast<void>(pic.mask(irq));
    }

    void unmask()
    {
        static_cast<void>(pic.unmask(irq));
    }

    u32 read(u32 offset, u32 width)
    {
        const uptr p = window + offset;
        if (width == 1)
        {
            return *reinterpret_cast<volatile u8*>(p);
        }
        if (width == 2)
        {
            return *reinterpret_cast<volatile u16*>(p);
        }
        return *reinterpret_cast<volatile u32*>(p);
    }

    void write(u32 offset, u32 width, u32 value)
    {
        const uptr p = window + offset;
        if (width == 1)
        {
            *reinterpret_cast<volatile u8*>(p) = static_cast<u8>(value);
        }
        else if (width == 2)
        {
            *reinterpret_cast<volatile u16*>(p) = static_cast<u16>(value);
        }
        else
        {
            *reinterpret_cast<volatile u32*>(p) = value;
        }
    }

    Pic pic;
    u8 irq{};

private:
    u8 slot_, master_{}, slave_{}, elcr_{};
};

[[noreturn]] void uncertain(const TrapStack& traps)
{
    ok_x86_fatal_trap(traps.frame.vector, traps.frame.pc, traps.frame.error);
}

bool run(Service<Board>& service, Board& board)
{
    auto& [traps, context, translation] = rooms[0];
    auto& frame = traps.frame;
    frame = {};
    frame.pc = LL_CODE_BASE + storage.image.entry;
    frame.flags = 0x202;
    frame.cs = 8;
    frame.ss = 16;
    frame.sp = LL_STACK_TOP - 8;
    context = {};
    context.fp[0] = 0x7f;
    context.fp[1] = 0x03;
    context.fp[24] = 0x80;
    context.fp[25] = 0x1f;
    const Pointer idtr{sizeof(gates) - 1, reinterpret_cast<uptr>(gates)};
    const auto binding = service.generation();
    const auto park = reinterpret_cast<uptr>(ok_domain_park);
    Frame suspended{};
    bool guard_fault = false;
    start_probe_clock(Io::out);
    while (service.live())
    {
        const bool idle = service.waiting();
        if (idle)
        {
            frame.pc = park;
        }
        if (!smp::rcu_enter(smp::RcuMode::idle))
        {
            service.fault();
            break;
        }
        ok_domain_enter(&frame, translation.root(), &idtr, &context);
        smp::rcu_resume();
        if (context.root != translation.root() || context.frame != reinterpret_cast<uptr>(&frame) || frame.cs != 8
            || !(frame.flags & 0x200) || service.generation() != binding
            || (idle && (frame.pc < park || frame.pc >= reinterpret_cast<uptr>(ok_domain_park_end))))
        {
            uncertain(traps);
        }
        const bool in_image = frame.pc >= LL_CODE_BASE && frame.pc - LL_CODE_BASE < storage.image.size;
        if (!idle && !in_image && frame.vector != 14)
        {
            uncertain(traps);
        }
        if (frame.vector == 32)
        {
            static_cast<void>(board.pic.end_of_interrupt(0));
            service.tick();
        }
        else if (frame.vector == 32u + board.irq)
        {
            board.mask();
            static_cast<void>(board.pic.end_of_interrupt(board.irq));
            service.interrupt(binding);
        }
        else if (frame.vector == 39 || frame.vector == 47)
        {
            static_cast<void>(board.pic.end_of_interrupt(frame.vector - 32));
        }
        else if (!idle && frame.vector == 129)
        {
            if (frame.sp < LL_STACK_BASE || frame.sp >= LL_STACK_TOP)
            {
                service.fault();
                break;
            }
            service.trap();
            if (service.waiting())
            {
                suspended = frame;
            }
        }
        else if (!idle && frame.vector < 32 && (in_image || (frame.vector == 14 && (frame.error & 16))))
        {
            uptr cr2;
            asm volatile("mov %%cr2,%0" : "=r"(cr2));
            guard_fault = frame.vector == 14 && cr2 == LL_STACK_BASE - 8 && (frame.error & 3) == 2;
            service.fault();
        }
        else
        {
            uncertain(traps);
        }
        if (idle && !service.waiting())
        {
            frame = suspended;
        }
    }
    arch::x86::Pit::stop(Io::out);
    if (service.report().end == End::unsafe)
    {
        uncertain(traps);
    }
    context = {};
    traps = {};
    return guard_fault;
}

bool rejects_unapproved(const Policy& policy)
{
    Image captured{};
    if (admit(captured, fixture, manifest, {}))
    {
        return false;
    }
    u8 changed[sizeof(fixture)];
    __builtin_memcpy(changed, fixture, sizeof(fixture));
    changed[LL_PAGE] ^= 1;
    if (admit(captured, changed, manifest, policy))
    {
        return false;
    }
    auto target = std::to_array(manifest);
    target[12] ^= 1;
    if (admit(captured, fixture, target, policy))
    {
        return false;
    }
    auto wrong_target = policy;
    wrong_target.manifest = sha256(target);
    return !admit(captured, fixture, target, wrong_target);
}
} // namespace

void probe(Writer write)
{
    uptr flags, cr4;
    asm volatile("pushfq; pop %0; mov %%cr4,%1" : "=r"(flags), "=r"(cr4));
    if ((flags & 0x200) || (cr4 & (1u << 18)) || smp::current_cpu() != 0 || smp::kernel_lock.owned_by_current_cpu()
        || !arch::execution::initialize())
    {
        write("OK_LIBLINUX refused=cpu\n");
        return;
    }
    asm volatile("mov %%cr3,%0" : "=r"(ok_domain_root[0]));
    Policy policy{.authority = Authority::exact};
    __builtin_memcpy(policy.image.data(), approved_image, sizeof(approved_image));
    __builtin_memcpy(policy.manifest.data(), approved_manifest, sizeof(approved_manifest));
    static_assert(sizeof(approved_image) == 32 && sizeof(approved_manifest) == 32);
    if (!rejects_unapproved(policy))
    {
        write("OK_LIBLINUX failed=admission\n");
        return;
    }
    write("OK_LIBLINUX admission=checked\n");
    static constinit Supervisor supervisor{};
    install_tables(rooms[0].traps);
    for (const auto scenario : {1u, 2u, 3u, 0u})
    {
        Board board{};
        Service service(supervisor, storage, board);
        const auto started = service.start(fixture, manifest, policy, scenario);
        if (!started)
        {
            if (service.report().end == End::unsafe)
            {
                uncertain(rooms[0].traps);
            }
            write("OK_LIBLINUX refused=");
            write(started.message());
            write("\n");
            break;
        }
        const bool guard_fault = run(service, board);
        const auto& report = service.report();
        if (report.charged || report.peak != sizeof(Storage)
            || (scenario == 1 && (report.end != End::timeout || report.calls != 1 || report.stalled_ticks != 2))
            || (scenario == 2 && (report.end != End::fault || !guard_fault))
            || (scenario == 3 && (report.end != End::timeout || !report.submitted))
            || (!scenario && (report.end != End::stopped || report.interrupts != 2 || report.timers != 1)))
        {
            write("OK_LIBLINUX failed=worker\n");
            break;
        }
        write(
            scenario == 1   ? "OK_LIBLINUX spin=retired\n"
            : scenario == 2 ? "OK_LIBLINUX guard=retired\n"
            : scenario == 3 ? "OK_LIBLINUX dma_timeout=reset\n"
                            : "OK_LIBLINUX block=pass reads=2 irq=2 timer=1 stop=clean charged=0\n"
        );
    }
    restore_tables();
}
} // namespace ok::domain::x86

namespace ok::domain::x86
{
namespace
{
class NetBus : public Board
{
public:
    NetBus()
        : Board(LL_NET_SLOT)
    {
    }

    bool reserve(u8 line)
    {
        // acknowledge() asks this device first, so another function may use the line too.
        irq = line;
        return true;
    }

    void release()
    {
    }

    void mask()
    {
        configure(4, (config(4) & 0xffffu) | 0x400u);
    }
};

// Enters a worker on this CPU and says why it came back.
class Cpu
{
public:
    explicit Cpu(Place place)
        : room_(rooms[static_cast<usize>(place)])
    {
    }

    template <class Backing>
    bool publish(Backing& s)
    {
        uptr cr4;
        asm volatile("mov %%cr3,%0; mov %%cr4,%1" : "=r"(ok_domain_root[0]), "=r"(cr4));
        if ((cr4 & (1u << 18)) || !publish_tables(room_, s))
        {
            return false;
        }
        auto& f = room_.traps.frame;
        f = {};
        f.pc = LL_IMAGE_BASE + s.program.entry;
        f.sp = LL_STACK_TOP - 8;
        f.cs = 8;
        f.ss = 16;
        f.flags = 0x202;
        limit_ = LL_IMAGE_BASE + s.program.code;
        auto& state = room_.context;
        state = {};
        state.fp[0] = 0x7f;
        state.fp[1] = 3;
        state.fp[24] = 0x80;
        state.fp[25] = 0x1f;
        return true;
    }

    [[nodiscard]] auto& driver()
    {
        return room_.translation.driver();
    }

    [[nodiscard]] auto& views()
    {
        return room_.translation.views();
    }

    bool retire()
    {
        room_.traps = {};
        room_.context = {};
        return room_.translation.retire();
    }

    [[noreturn]] void fail_stop()
    {
        uncertain(room_.traps);
    }

    Exit enter()
    {
        auto& f = room_.traps.frame;
        const uptr root = room_.translation.root();
        auto& timer = arch::x86::pc_timer();
        const Pointer idtr{sizeof(gates) - 1, reinterpret_cast<uptr>(gates)};
        timer.arm({arch::x86::Shot::never, LL_TICK_NS}, false);
        install_tables(room_.traps);
        // No global kernel window translations may survive the switch.
        flush();
        ok_domain_enter(&f, root, &idtr, &room_.context);
        uptr fault;
        asm volatile("mov %%cr2,%0" : "=r"(fault));
        restore_tables();
        smp::rcu_resume();
        if (room_.context.root != root || room_.context.frame != reinterpret_cast<uptr>(&f) || f.cs != 8
            || !(f.flags & 0x200) || f.vector == 2 || f.vector == 8 || f.vector == 18)
        {
            uncertain(room_.traps);
        }
        const auto vector = f.vector;
        const bool interrupt = (vector >= 32 && vector < 96) || vector == 239 || vector == 240 || vector == 255;
        const bool expired = interrupt && arch::execution::domain_interrupt(vector);
        timer.cancel();
        // A jump through a bad pointer ends the domain, like any other fault of the driver.
        if (vector != 14 && (f.pc < LL_IMAGE_BASE || f.pc >= limit_))
        {
            return Exit::fault;
        }
        if (interrupt)
        {
            return expired ? Exit::timer : Exit::interrupt;
        }
        if (vector == 129 && f.sp >= LL_STACK_BASE && f.sp < LL_STACK_TOP)
        {
            return Exit::call;
        }
        return vector == 14 && fault == LL_STACK_BASE - 8 && (f.error & 3) == 2 ? Exit::guard : Exit::fault;
    }

protected:
    Room& room_;

private:
    uptr limit_{};
};

class Machine final
    : public NetBus
    , public Cpu
{
public:
    using Cpu::publish;
    using Cpu::retire;
    Route<Machine> route{*this};

    explicit Machine(Place place)
        : Cpu(place)
    {
    }

    bool map(u64 base)
    {
        return room_.translation.map(base);
    }

    u64 take()
    {
        return route.take();
    }

    bool claim(u64 generation)
    {
        if (!lease_.claim())
        {
            return false;
        }
        const auto line = interrupt::pci_intx_line(LL_NET_SLOT, 1, irq);
        return line && route.bind(line.value(), generation);
    }

    bool acknowledge()
    {
        // A remote bottom half borrows only the ISR page until unbind joins it.
        const bool pending = (read(0x1000, 1) & 3) != 0;
        asm volatile("invlpg (%0)" ::"r"(window + 0x1000) : "memory");
        return pending;
    }

    u64 features()
    {
        write(20, 1, 1);
        write(20, 1, 3);
        write(0, 4, 0);
        const u64 low = read(4, 4);
        write(0, 4, 1);
        return low | (u64{read(4, 4)} << 32);
    }

    bool negotiate(u64 features)
    {
        for (u32 bank : {0u, 1u})
        {
            write(8, 4, bank);
            write(12, 4, static_cast<u32>(features >> (bank * 32)));
        }
        write(20, 1, 11);
        return read(20, 1) == 11;
    }

    bool bind(u32 index, Queue& q)
    {
        write(22, 2, index);
        if (read(22, 2) != index || read(24, 2) < LL_NET_COUNT || read(28, 2) || read(30, 2) != index)
        {
            return false;
        }
        write(24, 2, LL_NET_COUNT);
        const auto set = [&](u32 reg, const void* field)
        {
            const auto address = arch::physical_address(field);
            write(reg, 4, static_cast<u32>(address));
            write(reg + 4, 4, static_cast<u32>(address >> 32));
        };
        set(32, &q);
        set(40, &q.flags);
        set(48, &q.device_flags);
        write(28, 2, 1);
        return read(24, 2) == LL_NET_COUNT && read(28, 2) == 1;
    }

    bool ready()
    {
        if (!lease_.master())
        {
            return false;
        }
        write(20, 1, 15);
        return read(20, 1) == 15;
    }

    u64 config()
    {
        for (unsigned n = 0; n < 4 && read(20, 1) == 15; ++n)
        {
            const u32 before = read(21, 1);
            const u64 low = read(0x2000, 4);
            const u64 high = read(0x2004, 4);
            if (before == read(21, 1))
            {
                return low | ((high & 0x1ffff) << 32);
            }
        }
        return ~u64{0};
    }

    void kick(u32 index)
    {
        write(0x3000 + 4 * index, 2, index);
    }

    void permissions(u32 mask)
    {
        room_.translation.permissions(mask);
    }

    Fence fence()
    {
        const bool closed = route.close();
        const auto result = lease_.fence();
        return closed ? result : Fence::unsafe;
    }

private:
    BlockLease<NetBus, LL_NET_PCI_ID> lease_{*this};
};
} // namespace
} // namespace ok::domain::x86

namespace ok::domain
{
int worker(void* place)
{
    return run_domain<x86::Machine, x86::Cpu, LL_X86_64>(static_cast<Place>(reinterpret_cast<uptr>(place)));
}
} // namespace ok::domain
