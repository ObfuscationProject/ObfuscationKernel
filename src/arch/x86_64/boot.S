// Match KERNEL_BASE in linker.ld. The loader and pre-paging code use LMAs.
.set KBASE, -0x80000000
#define PHYS(symbol) (symbol - KBASE)
.section .multiboot, "a"
.align 4
multiboot_header:
    .long 0x1badb002
    .long 0x00010003
    .long -(0x1badb002 + 0x00010003)
    .long PHYS(multiboot_header)
    .long 0x00100000
    .long PHYS(_kernel_file_end)
    .long PHYS(_kernel_end)
    .long _start

.section .text.boot, "ax"
.code32
.global boot_entry
.type boot_entry, @function
boot_entry:
    cli
    mov %eax, %esi
    mov $PHYS(boot_stack_top), %esp
    cld
    // These NOLOAD tables can lie beyond the BIOS payload's padded extent.
    // Clear every entry before paging; physical RAM need not start at zero.
    mov $PHYS(boot_pml4), %edi
    xor %eax, %eax
    mov $(8 * 1024), %ecx
    rep stosl

    // The bootstrap branch has just the non-global 2 MiB entry.
    movl $(PHYS(low_pdpt) + 3), PHYS(boot_pml4)
    movl $(PHYS(low_pd) + 3), PHYS(low_pdpt)
    movl $0x83, PHYS(low_pd)
    movl $(PHYS(boot_pdpt) + 3), PHYS(boot_pml4) + 511 * 8
    movl $(PHYS(boot_pd) + 3), PHYS(boot_pdpt) + 510 * 8
    movl $(PHYS(firmware_pd) + 3), PHYS(boot_pdpt) + 508 * 8
    movl $(PHYS(firmware_pd) + 4096 + 3), PHYS(boot_pdpt) + 509 * 8

    // boot_pd and the two pages of firmware_pd, which follow it: the first GiB
    // for managed memory, the next two for firmware discovery.
    mov $PHYS(boot_pd), %edi
    mov $0x83, %eax
    mov $1536, %ecx
1:
    mov %eax, (%edi)
    add $0x200000, %eax
    add $8, %edi
    loop 1b

    // The 2 MiB holding the I/O APIC (0xfec00000) and the 2 MiB holding the
    // xAPIC registers (0xfee00000), uncached (PCD|PWT). User spaces share this
    // supervisor branch, so traps on a user CR3 reach both.
    movl $0xfec0009b, PHYS(boot_pd_high) + 502 * 8
    movl $0xfee0009b, PHYS(boot_pd_high) + 503 * 8
    // The two times 32 MiB where drivers place PCI BARs (0xe0000000, entries
    // 256..271, and 0xf8000000, entries 448..463; ok/arch/pci_window.hpp,
    // checked by execution::initialize), uncached too.
    mov $0xe000009b, %eax
    mov $PHYS(boot_pd_high) + 256 * 8, %edi
    mov $16, %ecx
3:
    mov %eax, (%edi)
    add $0x200000, %eax
    add $8, %edi
    loop 3b
    mov $0xf800009b, %eax
    mov $PHYS(boot_pd_high) + 448 * 8, %edi
    mov $16, %ecx
4:
    mov %eax, (%edi)
    add $0x200000, %eax
    add $8, %edi
    loop 4b
    mov $PHYS(boot_pd_high), %eax
    or $0x03, %eax
    mov %eax, PHYS(boot_pdpt) + 511 * 8

    mov %cr4, %eax
    or $0x620, %eax
    mov %eax, %cr4

    mov %cr0, %eax
    and $0xfffffffb, %eax
    or $0x00000002, %eax
    mov %eax, %cr0

    mov $PHYS(boot_pml4), %eax
    mov %eax, %cr3

    mov $0xc0000080, %ecx
    rdmsr
    or $0x100, %eax
    wrmsr

    lgdt PHYS(boot_gdt_descriptor)

    mov %cr0, %eax
    or $0x80000001, %eax
    mov %eax, %cr0

    ljmp $0x08, $PHYS(long_mode_entry)

.code64
long_mode_entry:
    movabs $high_entry, %rax
    jmp *%rax
high_entry:
    lgdt high_gdt_descriptor(%rip)
    movq $0, boot_pml4(%rip)
    mov %cr3, %rax
    mov %rax, %cr3
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov $boot_stack_top, %rsp
    xor %rbp, %rbp

    mov $_bss_start, %rdi
    mov $_bss_end, %rcx
    sub %rdi, %rcx
    xor %eax, %eax
    rep stosb

    // In kernel mode GS_BASE holds the running CPU's block; this is CPU 0's.
    // Stand-alone probes linked without the execution backend have none.
    .weak ok_x86_cpu_locals
    movabs $ok_x86_cpu_locals, %rax
    test %rax, %rax
    jz .Lno_cpu_block
    mov %rax, (%rax)
    mov %rax, %rdx
    shr $32, %rdx
    mov $0xc0000101, %ecx
    wrmsr
.Lno_cpu_block:

    mov %esi, %edi
    mov %ebx, %esi
    xor %edx, %edx
    xor %ecx, %ecx
    call ok_boot_capture
    call kernel_main
2:
    hlt
    jmp 2b

// The far jump fetches this GDT with paging enabled and a low GDTR.
.align 8
boot_gdt:
    .quad 0
    .quad 0x00af9a000000ffff
    .quad 0x00af92000000ffff
boot_gdt_descriptor:
    .word boot_gdt_descriptor - boot_gdt - 1
    .long PHYS(boot_gdt)
high_gdt_descriptor:
    .word boot_gdt_descriptor - boot_gdt - 1
    .quad boot_gdt

.section .bootstrap_bss, "aw", @nobits
.align 4096
boot_pml4:
    .skip 4096
boot_pdpt:
    .skip 4096
boot_pd:
    .skip 4096
firmware_pd:
    .skip 8192
boot_pd_high:
    .skip 4096
low_pdpt:
    .skip 4096
low_pd:
    .skip 4096
.align 16
.global ok_service_stack_lower
ok_service_stack_lower:
boot_stack:
    .skip 1048576
.global ok_service_stack_top
ok_service_stack_top:
boot_stack_top:
