// EL1t uses SP_EL0. Exceptions select the supervisor's SP_EL1 even on a bad stack.
.section .text.domain,"ax"
.balign 4096
.global ok_domain_enter
.type ok_domain_enter,%function
ok_domain_enter:
    stp x19, x20, [sp, #-128]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mrs x2, vbar_el1
    mrs x3, sp_el0
    stp x2, x3, [sp, #96]
    mrs x2, cpacr_el1
    mrs x3, daif
    stp x2, x3, [sp, #112]
    msr daifset, #0xf
    // The fixture is built with general registers only.
    msr cpacr_el1, xzr
    mov x2, sp
    mrs x3, ttbr0_el1
    stp x2, x3, [x0, #288]
    mov sp, x0
    adr x2, .Lvectors
    msr vbar_el1, x2
    dsb ish
    msr ttbr0_el1, x1
    isb
    tlbi vmalle1
    dsb nsh
    isb
    ldp x2, x3, [sp, #248]
    msr sp_el0, x2
    msr elr_el1, x3
    ldr x2, [sp, #264]
    msr spsr_el1, x2
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    eret

.Lsync:
    stp x0, x1, [sp, #0]
    mrs x0, esr_el1
    mrs x1, far_el1
    stp x0, x1, [sp, #272]
    mov x0, #0
    b .Lreturn
.Lirq:
    stp x0, x1, [sp, #0]
    mov x0, #1
.Lreturn:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    mrs x2, sp_el0
    mrs x3, elr_el1
    stp x2, x3, [sp, #248]
    mrs x2, spsr_el1
    str x2, [sp, #264]
    mrs x1, ttbr0_el1
    str x1, [sp, #304]
    ldp x2, x3, [sp, #288]
    dsb ish
    msr ttbr0_el1, x3
    isb
    tlbi vmalle1
    dsb nsh
    isb
    mov sp, x2
    ldp x2, x3, [sp, #96]
    msr vbar_el1, x2
    msr sp_el0, x3
    ldp x2, x3, [sp, #112]
    msr cpacr_el1, x2
    isb
    msr daif, x3
    ldp x29, x30, [sp, #80]
    ldp x27, x28, [sp, #64]
    ldp x25, x26, [sp, #48]
    ldp x23, x24, [sp, #32]
    ldp x21, x22, [sp, #16]
    ldp x19, x20, [sp], #128
    ret
.Lfatal:
    msr daifset, #0xf
    wfe
    b .Lfatal
.balign 2048
.Lvectors:
    b .Lsync
    .balign 128
    b .Lirq
    .balign 128
    .rept 14
    b .Lfatal
    .balign 128
    .endr
.global ok_domain_code_end
ok_domain_code_end:
.size ok_domain_enter,.-ok_domain_enter
.section .note.GNU-stack,"",%progbits
