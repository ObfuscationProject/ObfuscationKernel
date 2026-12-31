/* SPDX-License-Identifier: MIT */
ENTRY(ll_entry)
PHDRS { code PT_LOAD FLAGS(5); }
SECTIONS
{
    . = 0x1000;
    .text :
    {
        *(.text*) *(.rodata*)
        ll_table = .;
        *(.got) *(.got.plt)
        ll_table_end = .;
    } :code
    /* The aarch64 linker always writes its reserved table words. An entry of the
       driver itself would need a relocation that the loader does not apply. */
    ASSERT(ll_table_end - ll_table <= LL_TABLE_RESERVED, "the driver uses a global offset table")
    /DISCARD/ : { *(.dynamic) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) *(.comment) *(.note*) }
}
