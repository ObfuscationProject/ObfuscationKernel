.section .text
.code64

// UserFrame offsets are checked by execution.cpp. The first 15 register slots
// match the push order below. The remaining slots are reserved for other ISAs.
.set FRAME_PC, 256
.set FRAME_SP, 264
.set FRAME_FLAGS, 272
.set FRAME_FP, 304

// CpuLocal offsets (cpu_local.hpp), checked by execution.cpp. Kernel GS_BASE
// is the running CPU's block.
.set CPU_RESUME_RSP, 16
.set CPU_USER_RSP, 24
.set CPU_STACK_TOP, 32
.set CPU_ACTIVE_FRAME, 40
.set CPU_KERNEL_FS, 48
.set CPU_KERNEL_FP, 64

.macro PUSH_REGISTERS
    push %rax
    push %rbx
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15
.endm

.macro POP_REGISTERS
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax
.endm

.global ok_spill_user_fp
.type ok_spill_user_fp, @function
ok_spill_user_fp:
    fxsave64 FRAME_FP(%rdi)
    fxrstor64 %gs:CPU_KERNEL_FP
    ret
.size ok_spill_user_fp, . - ok_spill_user_fp

.global ok_x86_execution_enter
.type ok_x86_execution_enter, @function
ok_x86_execution_enter:
    pushfq
    cli
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    push %rsi
    mov %rsp, %gs:CPU_RESUME_RSP
    mov %rdi, %gs:CPU_ACTIVE_FRAME
    test %rsi, %rsi
    jz .Lload_fp
    cmpl $0, (%rsi)
    jne .Lfp_ready
.Lload_fp:
    fxsave64 %gs:CPU_KERNEL_FP
    fxrstor64 FRAME_FP(%rdi)
.Lfp_ready:

    mov $0x1b, %ax
    mov %ax, %ds
    mov %ax, %es
    pushq $0x1b
    pushq FRAME_SP(%rdi)
    pushq FRAME_FLAGS(%rdi)
    pushq $0x23
    pushq FRAME_PC(%rdi)
    mov %rdi, %rax
    mov 0(%rax), %r15
    mov 8(%rax), %r14
    mov 16(%rax), %r13
    mov 24(%rax), %r12
    mov 32(%rax), %r11
    mov 40(%rax), %r10
    mov 48(%rax), %r9
    mov 56(%rax), %r8
    mov 64(%rax), %rbp
    mov 72(%rax), %rdi
    mov 80(%rax), %rsi
    mov 88(%rax), %rdx
    mov 96(%rax), %rcx
    mov 104(%rax), %rbx
    mov 112(%rax), %rax
    // IA32_KERNEL_GS_BASE holds the user GS base; exchange it for this CPU's.
    swapgs
    iretq
.size ok_x86_execution_enter, . - ok_x86_execution_enter

// SYSCALL does not load TSS.rsp0. Interrupts and DF are masked by IA32_FMASK
// before this entry; no instruction touches the untrusted user stack.
.global ok_x86_syscall_entry
.type ok_x86_syscall_entry, @function
ok_x86_syscall_entry:
    swapgs
    mov %rsp, %gs:CPU_USER_RSP
    mov %gs:CPU_STACK_TOP, %rsp
    // SYSCALL fixes the vector and selectors. Save once in the backend frame.
    cld
    push %rax
    mov %gs:CPU_ACTIVE_FRAME, %rax
    mov %r15, 0(%rax)
    mov %r14, 8(%rax)
    mov %r13, 16(%rax)
    mov %r12, 24(%rax)
    mov %r11, 32(%rax)
    mov %r10, 40(%rax)
    mov %r9, 48(%rax)
    mov %r8, 56(%rax)
    mov %rbp, 64(%rax)
    mov %rdi, 72(%rax)
    mov %rsi, 80(%rax)
    mov %rdx, 88(%rax)
    mov %rcx, 96(%rax)
    mov %rbx, 104(%rax)
    mov (%rsp), %rdx
    mov %rdx, 112(%rax)
    mov %rcx, FRAME_PC(%rax)
    mov %r11, FRAME_FLAGS(%rax)
    mov %gs:CPU_USER_RSP, %rdx
    mov %rdx, FRAME_SP(%rax)
    mov $0x10, %dx
    mov %dx, %ds
    mov %dx, %es
    mov %gs:CPU_RESUME_RSP, %rdx
    mov (%rdx), %rdx
    test %rdx, %rdx
    jz .Lsyscall_spill
    movl $1, (%rdx)
    jmp .Lsyscall_saved
.Lsyscall_spill:
    fxsave64 FRAME_FP(%rax)
    fxrstor64 %gs:CPU_KERNEL_FP
.Lsyscall_saved:
    mov $0xc0000100, %ecx
    mov %gs:CPU_KERNEL_FS, %rax
    mov %rax, %rdx
    shr $32, %rdx
    wrmsr
    mov %rsp, %rdi
    and $-16, %rsp
    call ok_x86_execution_syscall
    jmp .Lresume_kernel
.size ok_x86_syscall_entry, . - ok_x86_syscall_entry

.macro TRAP_NO_ERROR vector
.global ok_x86_trap_\vector
ok_x86_trap_\vector:
    pushq $0
    pushq $\vector
    jmp ok_x86_trap_common
.endm
.macro TRAP_ERROR vector
.global ok_x86_trap_\vector
ok_x86_trap_\vector:
    pushq $\vector
    jmp ok_x86_trap_common
.endm

// NMI and machine check use IST even from ring 3. GS may belong to either side.
.macro TRAP_FATAL vector
.global ok_x86_trap_\vector
ok_x86_trap_\vector:
    cld
    mov $\vector, %edi
    mov (%rsp), %rsi
    xor %edx, %edx
    and $-16, %rsp
    call ok_x86_fatal_trap
.endm

TRAP_NO_ERROR 0
TRAP_NO_ERROR 1
TRAP_FATAL 2
TRAP_NO_ERROR 3
TRAP_NO_ERROR 4
TRAP_NO_ERROR 5
TRAP_NO_ERROR 6
TRAP_NO_ERROR 7
TRAP_ERROR 8
TRAP_NO_ERROR 9
TRAP_ERROR 10
TRAP_ERROR 11
TRAP_ERROR 12
TRAP_ERROR 13
TRAP_ERROR 14
TRAP_NO_ERROR 15
TRAP_NO_ERROR 16
TRAP_ERROR 17
TRAP_FATAL 18
TRAP_NO_ERROR 19
TRAP_NO_ERROR 20
TRAP_ERROR 21
TRAP_NO_ERROR 22
TRAP_NO_ERROR 23
TRAP_NO_ERROR 24
TRAP_NO_ERROR 25
TRAP_NO_ERROR 26
TRAP_NO_ERROR 27
TRAP_NO_ERROR 28
TRAP_ERROR 29
TRAP_ERROR 30
TRAP_NO_ERROR 31
TRAP_NO_ERROR 32
TRAP_NO_ERROR 33
TRAP_NO_ERROR 34
TRAP_NO_ERROR 35
TRAP_NO_ERROR 36
TRAP_NO_ERROR 37
TRAP_NO_ERROR 38
TRAP_NO_ERROR 39
TRAP_NO_ERROR 40
TRAP_NO_ERROR 41
TRAP_NO_ERROR 42
TRAP_NO_ERROR 43
TRAP_NO_ERROR 44
TRAP_NO_ERROR 45
TRAP_NO_ERROR 46
TRAP_NO_ERROR 47
TRAP_NO_ERROR 48
TRAP_NO_ERROR 49
TRAP_NO_ERROR 50
TRAP_NO_ERROR 51
TRAP_NO_ERROR 52
TRAP_NO_ERROR 53
TRAP_NO_ERROR 54
TRAP_NO_ERROR 55
TRAP_NO_ERROR 56
TRAP_NO_ERROR 57
TRAP_NO_ERROR 58
TRAP_NO_ERROR 59
TRAP_NO_ERROR 60
TRAP_NO_ERROR 61
TRAP_NO_ERROR 62
TRAP_NO_ERROR 63
.irp vector,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95
    TRAP_NO_ERROR \vector
.endr
TRAP_NO_ERROR 239
TRAP_NO_ERROR 240
TRAP_NO_ERROR 255

// Every vector without its own stub.
.global ok_x86_trap_unexpected
ok_x86_trap_unexpected:
    pushq $0
    pushq $512
    jmp ok_x86_trap_common

ok_x86_trap_common:
    testb $3, 24(%rsp)
    jz 1f
    swapgs
ok_x86_trap_user:
    cld
    PUSH_REGISTERS
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %gs:CPU_RESUME_RSP, %rdx
    mov (%rdx), %rdx
    test %rdx, %rdx
    jz .Lspill_fp
    movl $0, (%rdx)
.Lspill_fp:
    mov %gs:CPU_ACTIVE_FRAME, %rax
    fxsave64 FRAME_FP(%rax)
    fxrstor64 %gs:CPU_KERNEL_FP
    mov $0xc0000100, %ecx
    mov %gs:CPU_KERNEL_FS, %rax
    mov %rax, %rdx
    shr $32, %rdx
    wrmsr
    mov %rsp, %rdi
    and $-16, %rsp
    call ok_x86_execution_trap
.Lresume_kernel:
    mov %gs:CPU_RESUME_RSP, %rsp
    add $8, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    popfq
    ret
1:
    // Kernel IRQs can occur outside native execution; acknowledge them without
    // turning a kernel fault into a user-process fault or changing its stack.
    cld
    PUSH_REGISTERS
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %rsp, %rbx
    mov %rsp, %rdi
    and $-16, %rsp
    sub $512, %rsp
    fxsave64 (%rsp)
    call ok_x86_execution_kernel_trap
    fxrstor64 (%rsp)
    mov %rbx, %rsp
    POP_REGISTERS
    add $16, %rsp
    iretq

.section .rodata
.align 8
.global ok_x86_execution_vectors
ok_x86_execution_vectors:
// Exceptions 0..31 and the platform lines and messages on vectors 32..95.
.irp vector,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95
    .quad ok_x86_trap_\vector
.endr
.section .note.GNU-stack,"",@progbits
