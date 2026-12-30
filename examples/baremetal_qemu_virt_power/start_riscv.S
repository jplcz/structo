// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// RISC-V entry of the power management test kernel, in S-mode as OpenSBI starts one hart: a0 has its number. And where
// the firmware goes on with a hart that it started, or that slept without its registers.

#if __riscv_xlen == 64
#define REG_S sd
#define REG_L ld
#define SZREG 8
#else
#define REG_S sw
#define REG_L lw
#define SZREG 4
#endif

.macro SET_GP
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
.endm

    .section .text.boot, "ax"
    .global _start
_start:
    SET_GP
    csrw    sie, zero
    la      t0, fault
    csrw    stvec, t0
    la      sp, __stack_top
    mv      s1, a0
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    REG_S   zero, 0(t0)
    addi    t0, t0, SZREG
    j       1b
2:  call    run_init_array
    mv      a0, s1
    call    test_main
3:  wfi
    j       3b

    .align  2
fault:
    csrr    a0, scause
    csrr    a1, sepc
    call    test_fault
    j       3b

// a1: the top of the stack.
    .global second_entry
second_entry:
    SET_GP
    mv      sp, a1
    call    second_main
    j       3b

// int save_registers(unsigned long *to): 0, and 1 when the hart goes on at resume_entry with `to` in a1.
    .global save_registers
save_registers:
    REG_S   ra, 0 * SZREG(a0)
    REG_S   sp, 1 * SZREG(a0)
    REG_S   tp, 2 * SZREG(a0)
    REG_S   s0, 3 * SZREG(a0)
    REG_S   s1, 4 * SZREG(a0)
    REG_S   s2, 5 * SZREG(a0)
    REG_S   s3, 6 * SZREG(a0)
    REG_S   s4, 7 * SZREG(a0)
    REG_S   s5, 8 * SZREG(a0)
    REG_S   s6, 9 * SZREG(a0)
    REG_S   s7, 10 * SZREG(a0)
    REG_S   s8, 11 * SZREG(a0)
    REG_S   s9, 12 * SZREG(a0)
    REG_S   s10, 13 * SZREG(a0)
    REG_S   s11, 14 * SZREG(a0)
    li      a0, 0
    ret
    .global resume_entry
resume_entry:
    SET_GP
    la      t0, fault
    csrw    stvec, t0
    REG_L   ra, 0 * SZREG(a1)
    REG_L   sp, 1 * SZREG(a1)
    REG_L   tp, 2 * SZREG(a1)
    REG_L   s0, 3 * SZREG(a1)
    REG_L   s1, 4 * SZREG(a1)
    REG_L   s2, 5 * SZREG(a1)
    REG_L   s3, 6 * SZREG(a1)
    REG_L   s4, 7 * SZREG(a1)
    REG_L   s5, 8 * SZREG(a1)
    REG_L   s6, 9 * SZREG(a1)
    REG_L   s7, 10 * SZREG(a1)
    REG_L   s8, 11 * SZREG(a1)
    REG_L   s9, 12 * SZREG(a1)
    REG_L   s10, 13 * SZREG(a1)
    REG_L   s11, 14 * SZREG(a1)
    li      a0, 1
    ret
