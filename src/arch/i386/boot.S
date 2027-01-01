// The BIOS entry and Multiboot addresses are physical until paging is on.
.set KBASE, 0x80000000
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
    cld
    // NOLOAD storage need not be zero. The low branch covers just this stub.
    mov $PHYS(boot_pdpt), %edi
    xor %eax, %eax
    mov $(4 * 1024), %ecx
    rep stosl
    movl $(PHYS(low_pd) + 1), PHYS(boot_pdpt)
    movl $0x83, PHYS(low_pd)
    movl $(PHYS(boot_pd) + 1), PHYS(boot_pdpt) + 16
    mov $PHYS(boot_pd), %edi
    mov $0x83, %eax
    mov $512, %ecx
1:
    mov %eax, (%edi)
    add $0x200000, %eax
    add $8, %edi
    loop 1b

    // The local APIC and PCI windows can be used before native initialization.
    movl $(PHYS(device_pd) + 1), PHYS(boot_pdpt) + 24
    movl $0xfec0009b, PHYS(device_pd) + 502 * 8
    movl $0xfee0009b, PHYS(device_pd) + 503 * 8
    .irp base, 0xe0000000, 0xf8000000
    mov $(\base + 0x9b), %eax
    mov $(PHYS(device_pd) + ((\base >> 21) & 511) * 8), %edi
    mov $16, %ecx
2:
    mov %eax, (%edi)
    add $0x200000, %eax
    add $8, %edi
    loop 2b
    .endr

    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov $PHYS(boot_pdpt), %eax
    mov %eax, %cr3
    mov %cr0, %eax
    or $0x80010000, %eax
    mov %eax, %cr0
    mov $high_entry, %eax
    jmp *%eax
high_entry:
    lgdt high_gdtr
    movl $0, boot_pdpt
    mov %cr3, %eax
    mov %eax, %cr3
    mov $boot_stack_top, %esp
    xor %ebp, %ebp

    mov $_bss_start, %edi
    mov $_bss_end, %ecx
    sub %edi, %ecx
    xor %eax, %eax
    rep stosb

    push $0
    push $0
    push %ebx
    push %esi
    call ok_boot_capture
    add $16, %esp
    call kernel_main
1:
    hlt
    jmp 1b

.align 8
boot_gdt:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
high_gdtr:
    .word high_gdtr - boot_gdt - 1
    .long boot_gdt

.section .bootstrap_bss, "aw", @nobits
.align 4096
boot_pdpt:
    .skip 4096
low_pd:
    .skip 4096
boot_pd:
    .skip 4096
device_pd:
    .skip 4096
.align 16
.global ok_service_stack_lower
ok_service_stack_lower:
boot_stack:
    .skip 1048576
.global ok_service_stack_top
ok_service_stack_top:
boot_stack_top:
