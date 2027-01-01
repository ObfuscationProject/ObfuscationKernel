#pragma once

#include "ok/arch/execution.hpp"
#include "ok/smp/smp.hpp"

namespace ok::arch::execution::x86
{
struct TaskState
{
    u32 previous{}, esp0{}, ss0{0x10};
    u32 esp1{}, ss1{}, esp2{}, ss2{};
    u32 cr3{}, eip{}, flags{2};
    u32 eax{}, ecx{}, edx{}, ebx{}, esp{}, ebp{}, esi{}, edi{};
    u32 es{0x10}, cs{8}, ss{0x10}, ds{0x10}, fs{}, gs{}, ldt{};
    u16 trap{}, io_bitmap_offset{sizeof(TaskState)};
};

static_assert(sizeof(TaskState) == 104);

// GS is reloaded from the local GDT before the trap bridge uses these offsets.
struct alignas(64) CpuLocal
{
    CpuLocal* self{};
    u32 logical{};
    uptr resume{};
    UserFrame* frame{};
    alignas(16) u8 fp[512]{};
    u16 kernel_fs{};
    u32 apic_id{};
    u64 tsc_offset{};
    u64 gdt[12]{};
    TaskState tss{};
    TaskState faults[3]{};
    bool executing{};
    Trap last_trap{};
};

extern CpuLocal ok_x86_cpu_locals[ok::smp::max_cpus];
inline constinit bool gs_ready{};

inline CpuLocal& this_cpu() noexcept
{
    if (!gs_ready)
    {
        return ok_x86_cpu_locals[0];
    }
    CpuLocal* self;
    asm volatile("mov %%gs:0, %0" : "=r"(self));
    return *self;
}

inline u64 clock_counter() noexcept
{
    u32 low, high;
    asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
    return ((u64{high} << 32) | low) - this_cpu().tsc_offset;
}

void prepare_cpu(ok::smp::CpuId cpu, u32 apic);
void load_cpu(ok::smp::CpuId cpu);
} // namespace ok::arch::execution::x86
