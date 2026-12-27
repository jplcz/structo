// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// RISC-V entry of the GDB test kernel, in M-mode as QEMU's virt board starts every hart with -bios none, and traps that
// save every register as a structo::debug::riscv_frame.

#if __riscv_xlen == 64
#define REG_S sd
#define REG_L ld
#define SZREG 8
#else
#define REG_S sw
#define REG_L lw
#define SZREG 4
#endif

#define FRAME (36 * SZREG)              // 34 values, and the stack stays aligned

    .section .text.boot, "ax"
    .global _start
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    csrw    mie, zero
    la      t0, trap_entry
    csrw    mtvec, t0
    csrr    t0, mhartid
    bnez    t0, second
    la      sp, __stack_top
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    REG_S   zero, 0(t0)
    addi    t0, t0, SZREG
    j       1b
2:  call    run_init_array
    call    kernel_main
3:  wfi
    j       3b

second:                                 // until the first hart sends it a software interrupt
    la      sp, __s_stack_top
    csrwi   mie, 8
4:  wfi
    csrr    t0, mip
    andi    t0, t0, 8
    beqz    t0, 4b
    call    second_main
    j       3b

// bool probe_copy(void *to, const void *from, size_t n): false if there is no such memory. trap() sends a fault in here
// to probe_failed.
    .global probe_copy
    .global probe_failed
probe_copy:
    beqz    a2, 6f
5:  lbu     a3, 0(a1)
    sb      a3, 0(a0)
    addi    a0, a0, 1
    addi    a1, a1, 1
    addi    a2, a2, -1
    bnez    a2, 5b
6:  li      a0, 1
    ret
probe_failed:
    li      a0, 0
    ret

    .align  2
trap_entry:
    addi    sp, sp, -FRAME
    .irp n, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    REG_S   x\n, \n * SZREG(sp)
    .endr
    addi    t0, sp, FRAME
    REG_S   t0, 2 * SZREG(sp)
    csrr    t0, mepc
    REG_S   t0, 32 * SZREG(sp)
    csrr    t0, mstatus
    REG_S   t0, 33 * SZREG(sp)
    csrr    a0, mcause
    mv      a1, sp
    call    trap                        // trap(kind, frame)
    REG_L   t0, 32 * SZREG(sp)
    csrw    mepc, t0
    REG_L   t0, 33 * SZREG(sp)
    csrw    mstatus, t0
    .irp n, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    REG_L   x\n, \n * SZREG(sp)
    .endr
    addi    sp, sp, FRAME               // The stack pointer stays: this kernel has one stack per hart.
    mret
