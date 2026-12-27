/* Assemble with -I to the directory of the recorded linux.elf. */
.section .rodata
.balign 16
.global ok_ppc_admission_elf_begin,ok_ppc_admission_elf_end
ok_ppc_admission_elf_begin:
.incbin "linux.elf"
ok_ppc_admission_elf_end:
.section .note.GNU-stack,"",@progbits
