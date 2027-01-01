.section .text.boot, "ax"
.global _start
.type _start, @function
_start:
    .option push
    .option norelax
    # Only hart 0 touches the boot stack and BSS.
    csrr t0, mhartid
    bnez t0, .Lpark
    la sp, boot_stack_top
    la t0, _bss_start
    la t1, _bss_end
1:
    bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:
#ifdef OK_ARCH_SMP_START
    la tp, ok_rv32_cpu_blocks
    la t0, ok_rv32_native_kernel_fault
    csrw mtvec, t0
#endif
    call ok_boot_capture
    call kernel_main
3:
    wfi
    j 3b
#ifdef OK_ARCH_SMP_START
# A parked hart has no stack and takes no trap (mstatus.MIE is clear); its
# MSIP only ends the wait. A start request in its mailbox entry names the
# entry point, stack, tp and logical id. Harts without an entry stay parked.
.Lpark:
    li t1, 8
    csrw mie, t1
    li t1, 16
    bgeu t0, t1, .Lpark_forever
    la t1, ok_riscv_hart_mailbox
    slli t2, t0, 4
    add t1, t1, t2
.Lpark_wait:
    li t2, 0x2000000
    slli t3, t0, 2
    add t2, t2, t3
4:
    # Clear MSIP before the check, so a request raised after it wakes the wfi.
    sw zero, 0(t2)
    fence
    lw t3, 0(t1)
    bnez t3, 5f
    wfi
    j 4b
5:
    fence
    lw sp, 4(t1)
    lw tp, 8(t1)
    lw a0, 12(t1)
    csrw mie, zero
    la t0, ok_rv32_native_kernel_fault
    csrw mtvec, t0
    jr t3
.Lpark_forever:
    csrw mie, zero
6:
    wfi
    j 6b

# A started hart that hotplug stops returns here from C++ (smp.cpp park_self)
# with interrupts off, its timer at its maximum and its stack no longer used.
# Clearing its entry tells the requester it parked; a later start fills it
# again. Nothing here uses the stack.
.global ok_riscv_hart_park
.type ok_riscv_hart_park, @function
ok_riscv_hart_park:
    csrr t0, mhartid
    li t1, 8
    csrw mie, t1
    li t1, 16
    bgeu t0, t1, .Lpark_forever
    la t1, ok_riscv_hart_mailbox
    slli t2, t0, 4
    add t1, t1, t2
    fence rw, w
    sw zero, 0(t1)
    j .Lpark_wait
.size ok_riscv_hart_park, . - ok_riscv_hart_park


# Not BSS: hart 0 clears BSS while parked harts may already read their entry.
.section .data
.align 6
.global ok_riscv_hart_mailbox
ok_riscv_hart_mailbox:
    .zero 16 * 16
#else
.Lpark:
    csrw mie, zero
4:
    wfi
    j 4b
#endif
    .option pop

.section .bootstrap_bss, "aw", @nobits
.align 12
.global ok_service_stack_lower
ok_service_stack_lower:
boot_stack:
    .skip 1048576
.global ok_service_stack_top
ok_service_stack_top:
boot_stack_top:
