#include "../../domain/runtime.hpp"
#include "../arm_common/gicv2.hpp"
#include "domain_memory.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/smp/bringup.hpp"

namespace ok::domain::arm
{
namespace
{
struct alignas(LL_PAGE) Frame
{
    u64 regs[31], sp, pc, flags, syndrome, fault, native_sp, native_root, root;
};

static_assert(offsetof(Frame, sp) == 248 && offsetof(Frame, syndrome) == 272 && offsetof(Frame, root) == 304);

// What the CPU needs to run one worker.
struct Room
{
    Frame frame{};
    Translation translation{};
};

constinit std::array<Room, places> rooms{};
extern "C" u64 ok_domain_enter(Frame*, uptr);
extern "C" u8 ok_domain_code_end[];

// Enters a worker on this CPU and says why it came back.
class Cpu
{
public:
    explicit Cpu(Place place)
        : frame(rooms[static_cast<usize>(place)].frame)
        , translation(rooms[static_cast<usize>(place)].translation)
    {
    }

    template <class Backing>
    bool publish(Backing& storage)
    {
        const auto code = reinterpret_cast<uptr>(ok_domain_enter);
        if (reinterpret_cast<uptr>(ok_domain_code_end) != code + LL_PAGE
            || !translation.initialize(storage, code, reinterpret_cast<uptr>(&frame)))
        {
            return false;
        }
        limit_ = LL_IMAGE_BASE + storage.program.code;
        frame.pc = LL_IMAGE_BASE + storage.program.entry;
        frame.sp = LL_STACK_TOP;
        frame.flags = 0x344;
        arch::publish_kernel_code(reinterpret_cast<uptr>(storage.program.image()), storage.program.code);
        asm volatile("ic iallu; dsb sy; isb" ::: "memory");
        return true;
    }

    [[nodiscard]] auto& driver()
    {
        return translation.driver;
    }

    [[nodiscard]] auto& views()
    {
        return translation.views;
    }

    bool retire()
    {
        translation.root.entries[1] = translation.root.entries[LL_PCI_HEAP_BASE >> 30] = 0;
        asm volatile("dsb ishst; tlbi vmalle1; dsb nsh; isb" ::: "memory");
        __builtin_memset(static_cast<void*>(&translation), 0, sizeof(translation));
        frame = {};
        return true;
    }

    [[noreturn]] void fail_stop()
    {
        for (;;)
        {
            asm volatile("msr daifset,#0xf; wfe" ::: "memory");
        }
    }

    Exit enter()
    {
        using arch::arm::GicV2;
        const uptr root = reinterpret_cast<uptr>(&translation.root);
        u64 frequency;
        asm volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
        asm volatile("msr cntp_tval_el0,%0; msr cntp_ctl_el0,%1; isb" ::"r"(frequency / 100), "r"(u64{1}) : "memory");
        const bool irq = ok_domain_enter(&frame, root);
        const u32 claim = irq ? GicV2::claim() : GicV2::spurious_id;
        asm volatile("msr cntp_ctl_el0,xzr; isb" ::: "memory");
        smp::rcu_resume();
        if (frame.root != root || (frame.flags & 0x8f) != 4)
        {
            fail_stop();
        }
        if (irq)
        {
            const u32 id = claim & 1023;
            if (id < 16)
            {
                asm volatile("dmb ish" ::: "memory");
                GicV2::complete(claim);
                static_cast<void>(smp::receive_ipi());
            }
            else if (id == GicV2::timer_ppi)
            {
                GicV2::complete(claim);
                ok_interrupt_tick();
                return Exit::timer;
            }
            else if (id >= 32 && id < 1020)
            {
                ok_interrupt_top_half(id);
            }
            else if (id < 1020)
            {
                GicV2::complete(claim);
            }
            return Exit::interrupt;
        }
        if (frame.pc < LL_IMAGE_BASE || frame.pc >= limit_)
        {
            return Exit::fault;
        }
        if ((frame.syndrome >> 26) == 0x15 && (frame.syndrome & 0xffff) == 0x81 && frame.sp >= LL_STACK_BASE
            && frame.sp <= LL_STACK_TOP && !(frame.sp & 15))
        {
            return Exit::call;
        }
        return (frame.syndrome >> 26) == 0x25 && (frame.syndrome & 0x7f) == 0x47 && frame.fault == LL_STACK_BASE - 8
                   ? Exit::guard
                   : Exit::fault;
    }

protected:
    Frame& frame;
    Translation& translation;

private:
    uptr limit_{};
};

class Machine final : public Cpu
{
public:
    Route<Machine> route{*this};

    explicit Machine(Place place)
        : Cpu(place)
    {
    }

    u64 take()
    {
        return route.take();
    }

    bool publish(NetStorage& storage)
    {
        storage_ = &storage;
        return Cpu::publish(storage);
    }

    void permissions(u32 mask)
    {
        translation.permissions(*storage_, mask);
    }

    bool claim(u64 generation)
    {
        usize selected = 32;
        for (usize i = 0; i < 32; ++i)
        {
            base_ = 0x0a000000 + i * 0x200;
            if (read(0) == 0x74726976 && read(4) == 2 && read(8) == 1)
            {
                if (selected != 32)
                {
                    return false;
                }
                selected = i;
            }
        }
        const auto line = interrupt::virtio_mmio_line(selected);
        if (!line)
        {
            return false;
        }
        base_ = 0x0a000000 + selected * 0x200;
        if (read(0x70) || !route.bind(line.value(), generation))
        {
            return false;
        }
        held_ = true;
        return true;
    }

    bool acknowledge()
    {
        const u32 bits = read(0x60) & 3;
        if (bits)
        {
            write(0x64, bits);
        }
        return bits != 0;
    }

    u64 features()
    {
        write(0x70, 1);
        write(0x70, 3);
        write(0x14, 0);
        const u64 low = read(0x10);
        write(0x14, 1);
        return low | (u64{read(0x10)} << 32);
    }

    bool negotiate(u64 features)
    {
        for (u32 bank : {0u, 1u})
        {
            write(0x24, bank);
            write(0x20, static_cast<u32>(features >> (bank * 32)));
        }
        write(0x70, 11);
        return read(0x70) == 11;
    }

    bool bind(u32 index, Queue& queue)
    {
        write(0x30, index);
        if (read(0x34) < LL_NET_COUNT || read(0x44))
        {
            return false;
        }
        write(0x38, LL_NET_COUNT);
        const auto set = [&](u32 reg, const void* field)
        {
            const auto address = reinterpret_cast<uptr>(field);
            write(reg, static_cast<u32>(address));
            write(reg + 4, static_cast<u32>(address >> 32));
        };
        set(0x80, &queue);
        set(0x90, &queue.flags);
        set(0xa0, &queue.device_flags);
        write(0x44, 1);
        return read(0x44) == 1;
    }

    bool ready()
    {
        write(0x70, 15);
        return read(0x70) == 15;
    }

    void kick(u32 index)
    {
        write(0x50, index);
    }

    u64 config()
    {
        for (unsigned i = 0; i < 4 && read(0x70) == 15; ++i)
        {
            const u32 generation = read(0xfc);
            const u64 low = read(0x100);
            const u64 high = read(0x104);
            if (generation == read(0xfc))
            {
                return low | ((high & 0x1ffff) << 32);
            }
        }
        return ~u64{0};
    }

    Fence fence()
    {
        if (!held_)
        {
            return Fence::drained;
        }
        const bool closed = route.close();
        write(0x70, 0);
        for (usize i = 0; i < 100000; ++i)
        {
            if (!read(0x70))
            {
                asm volatile("dsb sy" ::: "memory");
                return closed ? Fence::drained : Fence::unsafe;
            }
        }
        return Fence::unsafe;
    }

private:
    u32 read(u32 offset)
    {
        const u32 value = *reinterpret_cast<volatile u32*>(base_ + offset);
        asm volatile("dmb oshld" ::: "memory");
        return value;
    }

    void write(u32 offset, u32 value)
    {
        asm volatile("dmb oshst" ::: "memory");
        *reinterpret_cast<volatile u32*>(base_ + offset) = value;
    }

    uptr base_{};
    NetStorage* storage_{};
    bool held_{};
};
} // namespace
} // namespace ok::domain::arm

namespace ok::domain
{
int worker(void* place)
{
    return run_domain<arm::Machine, arm::Cpu, LL_AARCH64>(static_cast<Place>(reinterpret_cast<uptr>(place)));
}
} // namespace ok::domain
