/* SPDX-License-Identifier: MIT */
ENTRY(ll_entry)
PHDRS { code PT_LOAD FLAGS(5); }
SECTIONS
{
    . = 0x1000;
    .text :
    {
        *(.text*) *(.rodata*)
    } :code
    /DISCARD/ : { *(.dynamic) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) *(.comment) *(.note*) }
}
