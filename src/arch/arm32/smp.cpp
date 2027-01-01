#include "ok/arch/smp.hpp"

#include "../arm_common/gicv2.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/boot/fdt.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"

extern "C" void ok_arm32_secondary_entry();

namespace ok::arch::smp
{
namespace
{
struct NativePsci
{
    struct Start
    {
        uptr stack_top{}, cpu{}, entry{};
    };

    static_assert(offsetof(Start, stack_top) == 0 && offsetof(Start, cpu) == 4 && offsetof(Start, entry) == 8);
    static constexpr auto entry = ok_arm32_secondary_entry;
    static constexpr uptr ram_end = 0x50000000;
    static constexpr u32 affinity_info = 0x84000004;
    // Firmware can advertise the SMC64 alias. AArch32 uses SMC32.
    static constexpr u32 function_mask = ~(1u << 30);

    template <boot::CpuStartMethod Conduit>
    static i64 call(u32 function, u32 first, u32 second, u32 third)
    {
        register u32 r0 asm("r0") = function;
        register u32 r1 asm("r1") = first;
        register u32 r2 asm("r2") = second;
        register u32 r3 asm("r3") = third;
        if constexpr (Conduit == boot::CpuStartMethod::psci_smc)
        {
            asm volatile(".arch_extension sec\nsmc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
                         :
                         : "ip", "cc", "memory");
        }
        else
        {
            asm volatile(".arch_extension virt\nhvc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)
                         :
                         : "ip", "cc", "memory");
        }
        return static_cast<i32>(r0);
    }

    static u64 hardware_id()
    {
        u32 mpidr;
        asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
        return mpidr & 0xffffff;
    }

    static Status prepare(ok::smp::CpuId, Start&)
    {
        return {};
    }

    static void publish(const Start&)
    {
        // The boot translation maps RAM as noncacheable.
        asm volatile("dsb sy" : : : "memory");
    }

    static void disable_timer()
    {
        asm volatile("mcr p15, 0, %0, c14, c2, 1; isb" : : "r"(0) : "memory");
    }

    static void initialize_local()
    {
        disable_timer();
    }
};
} // namespace
} // namespace ok::arch::smp

#include "../arm_common/start.hpp"
