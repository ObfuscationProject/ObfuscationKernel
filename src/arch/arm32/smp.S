.syntax unified
.arch armv7-a
.arm
.section .bss
.balign 16384
.global ok_arm32_kernel_root
ok_arm32_kernel_root:
    .space 16384

.section .text
.global ok_arm32_secondary_entry
.type ok_arm32_secondary_entry,%function
ok_arm32_secondary_entry:
    cpsid if
    ldr sp, [r0]
    ldr r4, [r0, #8]
    ldr r0, [r0, #4]
    bl ok_arm32_enable_mmu
    bx r4

// r0 is the logical CPU number. Preserve the boot handoff in r4-r10.
.global ok_arm32_enable_mmu
.type ok_arm32_enable_mmu,%function
ok_arm32_enable_mmu:
    mcr p15, 0, r0, c13, c0, 4
    mrc p15, 0, r1, c1, c0, 1
    orr r1, r1, #0x40
    mcr p15, 0, r1, c1, c0, 1
    clrex
    dsb sy
    mov r1, #0
    mcr p15, 0, r1, c2, c0, 2
    ldr r2, =ok_arm32_kernel_root + 2
    mcr p15, 0, r2, c2, c0, 0
    mov r2, #1
    mcr p15, 0, r2, c3, c0, 0
    isb
    mcr p15, 0, r1, c8, c7, 0
    dsb sy
    isb
    mrc p15, 0, r1, c1, c0, 0
    ldr r2, =0x32003306
    bic r1, r1, r2
    orr r1, r1, #0x800000
    orr r1, r1, #1
    mcr p15, 0, r1, c1, c0, 0
    isb
    bx lr

#ifdef OK_ENABLE_TEST_POINTS
.section .rodata
.balign 4096
.global ok_smp32_loop
ok_smp32_loop:
    movw r0, #0x1000
    movt r0, #0x1000
1:
    ldr r1, [r0]
    cmp r1, #0
    beq 1b
    svc 0
.balign 4096
#endif
.section .note.GNU-stack,"",%progbits
