#include "ok/arch/smp.hpp"

#include "../arm_common/gicv2.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/boot/fdt.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "secondary.hpp"

extern "C" void ok_aarch64_secondary_entry();

namespace ok::arch::smp
{
namespace
{
struct NativePsci
{
    using Start = aarch64::SecondaryStart;
    static constexpr auto entry = ok_aarch64_secondary_entry;
    static constexpr uptr ram_end = 0x80000000;
    static constexpr u32 affinity_info = 0xc4000004;
    static constexpr u32 function_mask = ~u32{0};

    // SMCCC: x0..x3 carry the call, x0 the result; x4..x17 may be clobbered.
    template <boot::CpuStartMethod Conduit>
    static i64 call(u64 function, u64 first, u64 second, u64 third)
    {
        register u64 x0 asm("x0") = function;
        register u64 x1 asm("x1") = first;
        register u64 x2 asm("x2") = second;
        register u64 x3 asm("x3") = third;
        if constexpr (Conduit == boot::CpuStartMethod::psci_smc)
        {
            asm volatile(
                "smc #0"
                : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                :
                : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
            );
        }
        else
        {
            asm volatile(
                "hvc #0"
                : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                :
                : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
            );
        }
        return static_cast<i32>(x0);
    }

    static u64 hardware_id()
    {
        u64 mpidr;
        asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        return mpidr & 0xff00ffffff;
    }

    static Status prepare(ok::smp::CpuId cpu, Start& block)
    {
        return aarch64::prepare_secondary(cpu, block);
    }

    static void publish(const Start& start)
    {
        const void* object = &start;
        constexpr usize size = sizeof(Start);
        u64 cache_type;
        asm volatile("mrs %0, ctr_el0" : "=r"(cache_type));
        const usize line = usize{4} << ((cache_type >> 16) & 15);
        const auto begin = reinterpret_cast<uptr>(object) & ~(line - 1);
        for (auto address = begin; address < reinterpret_cast<uptr>(object) + size; address += line)
        {
            asm volatile("dc cvac, %0" : : "r"(address) : "memory");
        }
        asm volatile("dsb sy" : : : "memory");
    }

    static void disable_timer()
    {
        asm volatile("msr cntp_ctl_el0, xzr; isb" : : : "memory");
    }

    static void initialize_local()
    {
        // EL0 reads the same virtual counter as the boot CPU.
        u64 control;
        asm volatile("mrs %0, cntkctl_el1" : "=r"(control));
        asm volatile("msr cntkctl_el1, %0" : : "r"(control | 2) : "memory");
        disable_timer();
        ok::arch::aarch64::prepare_local_tlb_tags();
    }
};
} // namespace
} // namespace ok::arch::smp

#include "../arm_common/start.hpp"
