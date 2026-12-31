ENTRY(_start)

KERNEL_BASE = 0xffffffff80000000;
_start = boot_entry - KERNEL_BASE;

SECTIONS
{
    . = KERNEL_BASE + 0x00100000;
    _kernel_start = .;

    .multiboot ALIGN(4K) : AT(ADDR(.multiboot) - KERNEL_BASE)
    {
        KEEP(*(.multiboot))
    }

    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_BASE)
    {
        KEEP(*(.text.boot))
        ASSERT(. <= KERNEL_BASE + 0x200000, "bootstrap exceeds temporary mapping");
        *(.text*)
    }
    ASSERT(_start == 0x101000, "BIOS entry moved")

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_BASE)
    {
        *(.rodata*)
        *(.eh_frame*)
    }

    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_BASE)
    {
        *(.data*)
        *(.dtors*)
    }

    _kernel_file_end = .;

    .bss ALIGN(4K) (NOLOAD) : AT(ADDR(.bss) - KERNEL_BASE)
    {
        _bss_start = .;
        *(COMMON)
        *(.bss)
        *(.bss*)
        _bss_end = .;
    }

    .bootstrap_bss ALIGN(4K) (NOLOAD) : AT(ADDR(.bootstrap_bss) - KERNEL_BASE)
    {
        _kernel_bootstrap_start = .;
        *(.bootstrap_bss)
        _kernel_bootstrap_end = .;
    }

    _kernel_end = .;
    ASSERT(_kernel_end <= KERNEL_BASE + 0x40000000, "image exceeds direct map")
}
