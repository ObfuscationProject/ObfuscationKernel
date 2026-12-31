// Only this page executes on both translations. Both roots use PCID zero
// with global translations flushed before the first entry.
.section .text.domain,"ax"
.balign 4096
.code64
.global ok_domain_enter
.type ok_domain_enter,@function

.macro SAVE_BASES reg
    mov $0xc0000100, %ecx
    .irp offset,512,520,528
        rdmsr
        mov %eax, \offset(\reg)
        mov %edx, \offset+4(\reg)
        inc %ecx
    .endr
.endm
.macro LOAD_BASES reg
    mov $0xc0000100, %ecx
    .irp offset,512,520,528
        mov \offset(\reg), %eax
        mov \offset+4(\reg), %edx
        wrmsr
        inc %ecx
    .endr
.endm

// rdi = IST frame, rsi = private root, rdx = private IDTR,
// rcx = native-only continuation and floating point state.
ok_domain_enter:
    pushfq
    cli
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rcx, %rbx
    mov %rcx, ok_domain_context(%rip)
    mov %rsp, 536(%rbx)
    sidt 544(%rbx)
    lidt (%rdx)
    fxsave64 (%rbx)
    SAVE_BASES %rbx
    add $560, %rbx
    LOAD_BASES %rbx
    fxrstor64 (%rbx)
    mov %rdi, %rsp
    mov %rsi, %cr3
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
    add $16, %rsp
    iretq
.size ok_domain_enter,.-ok_domain_enter

// Park only after checking both event sources with IF clear. An interrupt
// pending before the IRET also returns to the scheduler.
.global ok_domain_park
ok_domain_park:
    hlt
    jmp ok_domain_park
.global ok_domain_park_end
ok_domain_park_end:

.macro VECTOR n
.Ltrap\n:
    .if (\n!=8)&&(\n!=10)&&(\n!=11)&&(\n!=12)&&(\n!=13)&&(\n!=14)&&(\n!=17)&&(\n!=21)&&(\n!=29)&&(\n!=30)
        pushq $0
    .endif
    pushq $\n
    jmp .Lreturn
.endm
.irp v,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,129,239,240,255,256
    VECTOR \v
.endr

.Lreturn:
    cld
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
    mov %cr3, %rsi
    mov ok_domain_root(%rip), %rax
    mov %rax, %cr3
    mov ok_domain_context(%rip), %rbx
    mov %rsi, 1096(%rbx)
    mov %rsp, 1104(%rbx)
    mov 536(%rbx), %rsp
    lidt 544(%rbx)
    add $560, %rbx
    fxsave64 (%rbx)
    SAVE_BASES %rbx
    sub $560, %rbx
    mov $0x10, %ax
    mov %ax, %ss
    mov %ax, %ds
    mov %ax, %es
    LOAD_BASES %rbx
    fxrstor64 (%rbx)
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    popfq
    ret
.balign 4096
.global ok_domain_code_end
ok_domain_code_end:

.section .rodata
.balign 8
.global ok_domain_vectors
ok_domain_vectors:
.irp v,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,129,239,240,255,256
    .quad .Ltrap\v
.endr
.section .note.GNU-stack,"",@progbits
