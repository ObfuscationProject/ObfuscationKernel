// The startup root covers the low trampoline and its high direct alias.
.set KBASE, 0x80000000
.set BASE, 0x8000
#define ABS(label) (label - ok_x86_smp_trampoline + BASE)
.section .rodata
.align 16
.global ok_x86_smp_trampoline
ok_x86_smp_trampoline:
.code16
    cli
    cld
    xor %ax, %ax
    mov %ax, %ds
    movl $1, ABS(arrived)
    lgdtl ABS(gdtr)
    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0
    ljmpl $8, $ABS(protected)
.code32
protected:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov ABS(cr4), %eax
    mov %eax, %cr4
    mov $0xc0000080, %ecx
    rdmsr
    or $0x800, %eax
    wrmsr
    mov ABS(cr3), %eax
    mov %eax, %cr3
    mov ABS(cr0), %eax
    mov %eax, %cr0
    // Validate the intended destination after snapshotting all parameters.
    mov ABS(stack), %esi
    mov ABS(cpu), %edi
    mov ABS(entry), %ebp
    mov ABS(kernel_root), %esp
    mov $1, %eax
    cpuid
    shr $24, %ebx
    inc %ebx
    cmp ABS(apic), %ebx
    jne 1f
    mov $(ABS(2f) + KBASE), %eax
    jmp *%eax
2:
    mov %esp, %cr3
    mov %esi, %esp
    sub $12, %esp
    push %edi
    call *%ebp
1:
    cli
    hlt
    jmp 1b
.align 8
gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
gdtr:
    .word gdtr - gdt - 1
    .long ABS(gdt)

.align 8
.global ok_x86_smp_trampoline_parameters
ok_x86_smp_trampoline_parameters:
arrived: .quad 0
cr0: .quad 0
cr3: .quad 0
cr4: .quad 0
entry: .quad 0
apic: .quad 0
stack: .quad 0
cpu: .quad 0
kernel_root: .quad 0
.global ok_x86_smp_trampoline_end
ok_x86_smp_trampoline_end:
.section .note.GNU-stack,"",@progbits

#ifdef OK_ENABLE_TEST_POINTS
.section .rodata
.balign 4096
.global ok_smp32_loop
ok_smp32_loop:
    cmpl $0, 0x11000
    je ok_smp32_loop
    int $0x80
.balign 4096
#endif
