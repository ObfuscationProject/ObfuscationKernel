/* SPDX-License-Identifier: MIT */
/* A driver image: three loads at the fixed place that split_net.h names, without relocations. */
ENTRY(ll_entry)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 0x40040000;
    .text : { *(.text .text.*) } :text
    . = ALIGN(0x1000);
    /* One word keeps each load present when a driver has nothing for it. */
    /* The entry functions of a program of several modules, by level. */
    .rodata :
    {
        QUAD(0) *(.rodata .rodata.*) *(.got .got.plt)
        . = ALIGN(8);
        __start_ll_entries_1 = .;
        KEEP(*(ll_entries_1))
        __stop_ll_entries_1 = .;
        __start_ll_entries_2 = .;
        KEEP(*(ll_entries_2))
        __stop_ll_entries_2 = .;
    } :rodata
    . = ALIGN(0x1000);
    .data : { QUAD(0) *(.data .data.*) } :data
    .bss : { *(.bss .bss.* COMMON) } :data
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
