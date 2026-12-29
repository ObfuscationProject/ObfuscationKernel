#include "../../domain/boot.hpp"
#include "../../interrupt/pic8259.hpp"
#include "cpu_local.hpp"
#include "domain_memory.hpp"
#include "ok/arch/pci_config.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/rcu_state.hpp"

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
    alignas(16) Context ok_domain_context{};
    void ok_domain_enter(Frame*, uptr, const Pointer*, Context*);
    extern u8 ok_domain_code_end[], ok_domain_park[], ok_domain_park_end[];
    extern uptr ok_domain_vectors[50];
    [[noreturn]] void ok_x86_fatal_trap(uptr, uptr, uptr);
}

constinit Storage storage{};
constinit Translation<> translation{};
constinit Tables tables{};
alignas(LL_PAGE) constinit Gate gates[256]{};
constinit TrapStack traps{}, emergency{};

void prime_guard(Storage& s)
{
    static constinit Table dir{}, leaf{};
    auto* pdpt = table(table(ok_domain_root[0])->entries[0]);
    const uptr guard = LL_STACK_BASE - 8;
    leaf.entries[(guard >> 12) & 511] = reinterpret_cast<uptr>(&s.arena[0]) | rw | 0x100;
    dir.entries[0] = reinterpret_cast<uptr>(&leaf) | 3;
    pdpt->entries[1] = reinterpret_cast<uptr>(&dir) | 3;
    // The guarded-stack trial must displace a global writable translation.
    asm volatile("mov (%0),%%rax" ::"r"(guard) : "rax", "memory");
    pdpt->entries[1] = 0;
}

void install_tables()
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
        const uptr p = ok_domain_vectors[i < 48 ? i : i == 129 ? 48 : 49];
        const u8 stack = i == 2 || i == 8 || i == 18 || (i >= 48 && i != 129) ? 2 : 1;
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

class Board final
{
public:
    bool publish(Storage& s)
    {
        const auto code = reinterpret_cast<uptr>(ok_domain_enter);
        if (reinterpret_cast<uptr>(ok_domain_code_end) != code + LL_PAGE
            || !translation.initialize(ok_domain_root[0], s) || !translation.identity(code, rx)
            || !translation.identity(reinterpret_cast<uptr>(ok_domain_root), ro)
            || !translation.identity(reinterpret_cast<uptr>(&tables), ro)
            || !translation.identity(reinterpret_cast<uptr>(gates), ro)
            || !translation.identity(reinterpret_cast<uptr>(&traps), rw)
            || !translation.identity(reinterpret_cast<uptr>(&emergency), rw))
        {
            return false;
        }
        if (s.wire.header.scenario == 2)
        {
            prime_guard(s);
        }
        flush();
        return true;
    }

    void permissions(u32 pages, bool pinned, bool writing)
    {
        translation.permissions(pages, pinned, writing);
    }

    bool retire()
    {
        return translation.retire();
    }

    u32 config(u32 reg) const
    {
        return arch::pci_config_read({LL_SLOT, 0}, static_cast<u16>(reg));
    }

    void configure(u32 reg, u32 value)
    {
        arch::pci_config_write({LL_SLOT, 0}, static_cast<u16>(reg), value);
    }

    bool reserve(u8 line)
    {
        // No AP, native driver or router exists yet. Reject any PCI sharer.
        for (u8 slot = 0; slot < 32; ++slot)
        {
            for (u8 function = 0; function < 8; ++function)
            {
                const arch::PciFunction pci{slot, function};
                if (arch::pci_config_read(pci, 0) == ~0u || (slot == LL_SLOT && !function))
                {
                    continue;
                }
                const auto pin = arch::pci_config_read(pci, 0x3c);
                if (slot == LL_SLOT || ((pin & 0xff00) && (pin & 255) == line))
                {
                    return false;
                }
            }
        }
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
        return translation.map(base);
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
    u8 master_{}, slave_{}, elcr_{};
};

[[noreturn]] void uncertain()
{
    ok_x86_fatal_trap(traps.frame.vector, traps.frame.pc, traps.frame.error);
}

bool run(Service<Board>& service, Board& board)
{
    auto& frame = traps.frame;
    frame = {};
    frame.pc = LL_CODE_BASE + storage.image.entry;
    frame.flags = 0x202;
    frame.cs = 8;
    frame.ss = 16;
    frame.sp = LL_STACK_TOP - 8;
    auto& context = ok_domain_context;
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
            uncertain();
        }
        const bool in_image = frame.pc >= LL_CODE_BASE && frame.pc - LL_CODE_BASE < storage.image.size;
        if (!idle && !in_image && frame.vector != 14)
        {
            uncertain();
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
            uncertain();
        }
        if (idle && !service.waiting())
        {
            frame = suspended;
        }
    }
    if (service.report().end == End::unsafe)
    {
        uncertain();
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
    install_tables();
    for (const auto scenario : {1u, 2u, 3u, 0u})
    {
        Board board{};
        Service service(supervisor, storage, board);
        const auto started = service.start(fixture, manifest, policy, scenario);
        if (!started)
        {
            if (service.report().end == End::unsafe)
            {
                uncertain();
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
