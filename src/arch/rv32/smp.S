#ifdef OK_ENABLE_TEST_POINTS
.section .rodata
.balign 4096
.global ok_smp32_loop
ok_smp32_loop:
    lui t0, 0x40001
1:
    lw t1, 0(t0)
    beqz t1, 1b
    ecall
.balign 4096
#endif
