// Kernel task context switch per profile (ok/arch/task_switch.hpp). Exactly
// one profile's routine is assembled. ok_task_switch(&from.sp, to.sp) saves
// the callee-saved registers on the current stack, stores the stack pointer
// through its first argument, loads the second and restores from that frame;
// a frame prepare() built returns into ok_task_trampoline, which calls
// start(argument) from two callee-saved registers.

#include "ok/arch/task_switch.hpp"

extern "C" void ok_task_switch(ok::uptr* from_sp, ok::uptr to_sp);
extern "C" void ok_task_trampoline();

#if defined(__x86_64__)
asm(R"(
    .text
    .globl ok_task_switch
    .type ok_task_switch, @function
ok_task_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
ok_task_trampoline:
    movq %r12, %rdi
    callq *%r13
    ud2
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#elif defined(__i386__)
asm(R"(
    .text
    .globl ok_task_switch
    .type ok_task_switch, @function
ok_task_switch:
    movl 4(%esp), %eax
    movl 8(%esp), %edx
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl %esp, (%eax)
    movl %edx, %esp
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
ok_task_trampoline:
    pushl %esi
    calll *%ebx
    ud2
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#elif defined(__aarch64__)
asm(R"(
    .text
    .globl ok_task_switch
    .type ok_task_switch, %function
ok_task_switch:
    sub sp, sp, #96
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mov x9, sp
    str x9, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #96
    ret
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, %function
ok_task_trampoline:
    mov x0, x19
    blr x20
    brk #0
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#elif defined(__arm__)
asm(R"(
    .text
    .arm
    .globl ok_task_switch
    .type ok_task_switch, %function
ok_task_switch:
    push {r3-r11, lr}
    str sp, [r0]
    mov sp, r1
    pop {r3-r11, pc}
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, %function
ok_task_trampoline:
    mov r0, r4
    blx r5
    udf #0
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#elif defined(__riscv)
#if __riscv_xlen == 64
#define OK_TS_S "sd"
#define OK_TS_L "ld"
#define OK_TS_W "8"
#define OK_TS_FP "104"
#define OK_TS_FRAME "208"
#else
#define OK_TS_S "sw"
#define OK_TS_L "lw"
#define OK_TS_W "4"
#define OK_TS_FP "56"
#define OK_TS_FRAME "160"
#endif
// Integer slot i at i * W; floating-point slot j at FP + 8 * j.
#define OK_TS_INT(op, reg, slot) "    " op " " reg ", (" slot " * " OK_TS_W ")(sp)\n"
#define OK_TS_FLT(op, reg, slot) "    " op " " reg ", (" OK_TS_FP " + 8 * " slot ")(sp)\n"
#define OK_TS_REGS(i, f)                                                                                               \
    i("ra", "0") i("s0", "1") i("s1", "2") i("s2", "3") i("s3", "4") i("s4", "5") i("s5", "6") i("s6", "7")            \
        i("s7", "8") i("s8", "9") i("s9", "10") i("s10", "11") i("s11", "12") f("fs0", "0") f("fs1", "1")              \
            f("fs2", "2") f("fs3", "3") f("fs4", "4") f("fs5", "5") f("fs6", "6") f("fs7", "7") f("fs8", "8")          \
                f("fs9", "9") f("fs10", "10") f("fs11", "11")
#define OK_TS_SAVE_I(reg, slot) OK_TS_INT(OK_TS_S, reg, slot)
#define OK_TS_SAVE_F(reg, slot) OK_TS_FLT("fsd", reg, slot)
#define OK_TS_LOAD_I(reg, slot) OK_TS_INT(OK_TS_L, reg, slot)
#define OK_TS_LOAD_F(reg, slot) OK_TS_FLT("fld", reg, slot)
asm("    .text\n"
    "    .globl ok_task_switch\n"
    "    .type ok_task_switch, @function\n"
    "ok_task_switch:\n"
    "    addi sp, sp, -" OK_TS_FRAME
    "\n" OK_TS_REGS(OK_TS_SAVE_I, OK_TS_SAVE_F) "    " OK_TS_S " sp, 0(a0)\n"
                                                "    mv sp, a1\n" OK_TS_REGS(
                                                    OK_TS_LOAD_I,
                                                    OK_TS_LOAD_F
                                                ) "    addi sp, sp, " OK_TS_FRAME "\n"
                                                  "    ret\n"
                                                  "    .size ok_task_switch, . - ok_task_switch\n"
                                                  "    .globl ok_task_trampoline\n"
                                                  "    .type ok_task_trampoline, @function\n"
                                                  "ok_task_trampoline:\n"
                                                  "    mv a0, s0\n"
                                                  "    jalr s1\n"
                                                  "    ebreak\n"
                                                  "    .size ok_task_trampoline, . - ok_task_trampoline\n");
#elif defined(__loongarch__)
asm(R"(
    .text
    .globl ok_task_switch
    .type ok_task_switch, @function
ok_task_switch:
    addi.d $sp, $sp, -160
    st.d $ra, $sp, 0
    st.d $fp, $sp, 8
    st.d $s0, $sp, 16
    st.d $s1, $sp, 24
    st.d $s2, $sp, 32
    st.d $s3, $sp, 40
    st.d $s4, $sp, 48
    st.d $s5, $sp, 56
    st.d $s6, $sp, 64
    st.d $s7, $sp, 72
    st.d $s8, $sp, 80
    fst.d $fs0, $sp, 88
    fst.d $fs1, $sp, 96
    fst.d $fs2, $sp, 104
    fst.d $fs3, $sp, 112
    fst.d $fs4, $sp, 120
    fst.d $fs5, $sp, 128
    fst.d $fs6, $sp, 136
    fst.d $fs7, $sp, 144
    st.d $sp, $a0, 0
    move $sp, $a1
    ld.d $ra, $sp, 0
    ld.d $fp, $sp, 8
    ld.d $s0, $sp, 16
    ld.d $s1, $sp, 24
    ld.d $s2, $sp, 32
    ld.d $s3, $sp, 40
    ld.d $s4, $sp, 48
    ld.d $s5, $sp, 56
    ld.d $s6, $sp, 64
    ld.d $s7, $sp, 72
    ld.d $s8, $sp, 80
    fld.d $fs0, $sp, 88
    fld.d $fs1, $sp, 96
    fld.d $fs2, $sp, 104
    fld.d $fs3, $sp, 112
    fld.d $fs4, $sp, 120
    fld.d $fs5, $sp, 128
    fld.d $fs6, $sp, 136
    fld.d $fs7, $sp, 144
    addi.d $sp, $sp, 160
    jr $ra
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
ok_task_trampoline:
    move $a0, $s0
    jirl $ra, $s1, 0
    break 0
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#elif defined(__mips__) && defined(__mips64)
asm(R"(
    .text
    .set push
    .set reorder
    .globl ok_task_switch
    .type ok_task_switch, @function
    .ent ok_task_switch
ok_task_switch:
    daddiu $sp, $sp, -160
    sd $s0, 0($sp)
    sd $s1, 8($sp)
    sd $s2, 16($sp)
    sd $s3, 24($sp)
    sd $s4, 32($sp)
    sd $s5, 40($sp)
    sd $s6, 48($sp)
    sd $s7, 56($sp)
    sd $fp, 64($sp)
    sd $ra, 72($sp)
    sd $gp, 80($sp)
    sdc1 $f24, 96($sp)
    sdc1 $f25, 104($sp)
    sdc1 $f26, 112($sp)
    sdc1 $f27, 120($sp)
    sdc1 $f28, 128($sp)
    sdc1 $f29, 136($sp)
    sdc1 $f30, 144($sp)
    sdc1 $f31, 152($sp)
    sd $sp, 0($a0)
    move $sp, $a1
    ld $s0, 0($sp)
    ld $s1, 8($sp)
    ld $s2, 16($sp)
    ld $s3, 24($sp)
    ld $s4, 32($sp)
    ld $s5, 40($sp)
    ld $s6, 48($sp)
    ld $s7, 56($sp)
    ld $fp, 64($sp)
    ld $ra, 72($sp)
    ld $gp, 80($sp)
    ldc1 $f24, 96($sp)
    ldc1 $f25, 104($sp)
    ldc1 $f26, 112($sp)
    ldc1 $f27, 120($sp)
    ldc1 $f28, 128($sp)
    ldc1 $f29, 136($sp)
    ldc1 $f30, 144($sp)
    ldc1 $f31, 152($sp)
    daddiu $sp, $sp, 160
    jr $ra
    .end ok_task_switch
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
    .ent ok_task_trampoline
ok_task_trampoline:
    move $a0, $s0
    move $t9, $s1
    jalr $t9
    break
    .end ok_task_trampoline
    .size ok_task_trampoline, . - ok_task_trampoline
    .set pop
)");
#elif defined(__mips__)
asm(R"(
    .text
    .set push
    .set reorder
    .globl ok_task_switch
    .type ok_task_switch, @function
    .ent ok_task_switch
ok_task_switch:
    addiu $sp, $sp, -96
    sw $s0, 0($sp)
    sw $s1, 4($sp)
    sw $s2, 8($sp)
    sw $s3, 12($sp)
    sw $s4, 16($sp)
    sw $s5, 20($sp)
    sw $s6, 24($sp)
    sw $s7, 28($sp)
    sw $fp, 32($sp)
    sw $ra, 36($sp)
    sw $gp, 40($sp)
    sdc1 $f20, 48($sp)
    sdc1 $f22, 56($sp)
    sdc1 $f24, 64($sp)
    sdc1 $f26, 72($sp)
    sdc1 $f28, 80($sp)
    sdc1 $f30, 88($sp)
    sw $sp, 0($a0)
    move $sp, $a1
    lw $s0, 0($sp)
    lw $s1, 4($sp)
    lw $s2, 8($sp)
    lw $s3, 12($sp)
    lw $s4, 16($sp)
    lw $s5, 20($sp)
    lw $s6, 24($sp)
    lw $s7, 28($sp)
    lw $fp, 32($sp)
    lw $ra, 36($sp)
    lw $gp, 40($sp)
    ldc1 $f20, 48($sp)
    ldc1 $f22, 56($sp)
    ldc1 $f24, 64($sp)
    ldc1 $f26, 72($sp)
    ldc1 $f28, 80($sp)
    ldc1 $f30, 88($sp)
    addiu $sp, $sp, 96
    jr $ra
    .end ok_task_switch
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
    .ent ok_task_trampoline
ok_task_trampoline:
    move $a0, $s0
    move $t9, $s1
    jalr $t9
    break
    .end ok_task_trampoline
    .size ok_task_trampoline, . - ok_task_trampoline
    .set pop
)");
#elif defined(__powerpc__) || defined(__PPC__)
asm(R"(
    .text
    .globl ok_task_switch
    .type ok_task_switch, @function
ok_task_switch:
    stwu %r1, -96(%r1)
    mflr %r0
    stw %r0, 8(%r1)
    mfcr %r0
    stw %r0, 12(%r1)
    stmw %r14, 16(%r1)
    stw %r1, 0(%r3)
    mr %r1, %r4
    lmw %r14, 16(%r1)
    lwz %r0, 12(%r1)
    mtcrf 0xff, %r0
    lwz %r0, 8(%r1)
    mtlr %r0
    addi %r1, %r1, 96
    blr
    .size ok_task_switch, . - ok_task_switch
    .globl ok_task_trampoline
    .type ok_task_trampoline, @function
ok_task_trampoline:
    mr %r3, %r14
    mtctr %r15
    bctrl
    trap
    .size ok_task_trampoline, . - ok_task_trampoline
)");
#else
#error "ok_task_switch has no implementation for this profile"
#endif

namespace ok::arch
{
namespace
{
// Zeroes `bytes` below `sp` upward and returns the frame as words.
uptr* frame_at(uptr sp, usize bytes)
{
    auto* words = reinterpret_cast<uptr*>(sp);
    for (usize i = 0; i < bytes / sizeof(uptr); ++i)
    {
        words[i] = 0;
    }
    return words;
}
} // namespace

void KernelTaskSwitch::prepare(sched::TaskContext& to, uptr top, void (*start)(void*), void* argument)
{
    top &= ~uptr{15};
    const auto trampoline = reinterpret_cast<uptr>(&ok_task_trampoline);
    const auto entry = reinterpret_cast<uptr>(start);
    const auto data = reinterpret_cast<uptr>(argument);
#if defined(__x86_64__)
    // r15 r14 r13 r12 rbx rbp ret; the trampoline's call sees a 16-byte
    // aligned stack after the return pops the frame.
    const uptr sp = top - 72;
    auto* frame = frame_at(sp, 72);
    frame[2] = entry; // r13
    frame[3] = data;  // r12
    frame[6] = trampoline;
#elif defined(__i386__)
    // edi esi ebx ebp ret; the trampoline pushes the argument so the call
    // site is 16-byte aligned.
    const uptr sp = top - 32;
    auto* frame = frame_at(sp, 32);
    frame[1] = data;  // esi
    frame[2] = entry; // ebx
    frame[4] = trampoline;
#elif defined(__aarch64__)
    const uptr sp = top - 112;
    auto* frame = frame_at(sp, 112);
    frame[0] = data;        // x19
    frame[1] = entry;       // x20
    frame[11] = trampoline; // x30
#elif defined(__arm__)
    // r3 r4 ... r11 lr: 10 words, 8-byte aligned after the pop.
    const uptr sp = top - 48;
    auto* frame = frame_at(sp, 48);
    frame[1] = data;  // r4
    frame[2] = entry; // r5
    frame[9] = trampoline;
#elif defined(__riscv)
    constexpr usize frame_bytes = __riscv_xlen == 64 ? 208 : 160;
    const uptr sp = top - 16 - frame_bytes;
    auto* frame = frame_at(sp, frame_bytes);
    frame[0] = trampoline; // ra
    frame[1] = data;       // s0
    frame[2] = entry;      // s1
#elif defined(__loongarch__)
    const uptr sp = top - 16 - 160;
    auto* frame = frame_at(sp, 160);
    frame[0] = trampoline; // ra
    frame[2] = data;       // s0
    frame[3] = entry;      // s1
#elif defined(__mips__) && defined(__mips64)
    const uptr sp = top - 16 - 160;
    auto* frame = frame_at(sp, 160);
    frame[0] = data;       // s0
    frame[1] = entry;      // s1
    frame[9] = trampoline; // ra
#elif defined(__mips__)
    // 16 bytes above the frame stay the trampoline call's argument area.
    const uptr sp = top - 32 - 96;
    auto* frame = frame_at(sp, 96);
    frame[0] = data;       // s0
    frame[1] = entry;      // s1
    frame[9] = trampoline; // ra
#elif defined(__powerpc__) || defined(__PPC__)
    // The frame, then the trampoline's caller frame: a zero back chain and
    // the LR save word its callee writes.
    const uptr sp = top - 16 - 96;
    auto* frame = frame_at(sp, 96 + 16);
    frame[2] = trampoline; // LR
    frame[4] = data;       // r14
    frame[5] = entry;      // r15
#endif
    to.sp = sp;
}

void KernelTaskSwitch::switch_to(sched::TaskContext& from, sched::TaskContext& to)
{
    ok_task_switch(&from.sp, to.sp);
}

void enable_task_floating_point() noexcept
{
#if defined(__riscv)
    asm volatile("csrs mstatus, %0" : : "r"(uptr{1} << 13) : "memory"); // FS = Initial.
#endif
}

} // namespace ok::arch
