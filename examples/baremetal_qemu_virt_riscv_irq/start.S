// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Entry, trap vectors and the M-mode -> S-mode drop of the RISC-V interrupt controller test kernel, for RV64 and
// RV32. QEMU's virt board with -bios none starts every hart in M-mode at 0x8000'0000, with the devicetree's address
// in a1; hart 0 runs the test, test_main(devicetree).
//
// m_trap (mtvec) and s_trap (stvec) save the registers a C call may clobber on the current stack and call
// riscv_irq_trap(cause, epc, level). A machine-level interrupt taken while supervisor code runs lands in m_trap on the
// supervisor stack, like a nested interrupt.

#if __riscv_xlen == 64
#define REG_S sd
#define REG_L ld
#define SZREG 8
#else
#define REG_S sw
#define REG_L lw
#define SZREG 4
#endif

#define FRAME (16 * SZREG)

    .section .text.boot, "ax"
    .global _start
_start:
    csrr    t0, mhartid
    bnez    t0, park
    mv      s1, a1                  // The devicetree, kept across the calls below.
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    la      sp, __stack_top
    csrw    mie, zero
    la      t0, m_trap
    csrw    mtvec, t0
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    REG_S   zero, 0(t0)
    addi    t0, t0, SZREG
    j       1b
2:  call    run_init_array
    mv      a0, s1
    call    test_main
park:
    wfi
    j       park

.macro SAVE
    addi    sp, sp, -FRAME
    REG_S   ra, 0 * SZREG(sp)
    REG_S   t0, 1 * SZREG(sp)
    REG_S   t1, 2 * SZREG(sp)
    REG_S   t2, 3 * SZREG(sp)
    REG_S   a0, 4 * SZREG(sp)
    REG_S   a1, 5 * SZREG(sp)
    REG_S   a2, 6 * SZREG(sp)
    REG_S   a3, 7 * SZREG(sp)
    REG_S   a4, 8 * SZREG(sp)
    REG_S   a5, 9 * SZREG(sp)
    REG_S   a6, 10 * SZREG(sp)
    REG_S   a7, 11 * SZREG(sp)
    REG_S   t3, 12 * SZREG(sp)
    REG_S   t4, 13 * SZREG(sp)
    REG_S   t5, 14 * SZREG(sp)
    REG_S   t6, 15 * SZREG(sp)
.endm

.macro RESTORE
    REG_L   ra, 0 * SZREG(sp)
    REG_L   t0, 1 * SZREG(sp)
    REG_L   t1, 2 * SZREG(sp)
    REG_L   t2, 3 * SZREG(sp)
    REG_L   a0, 4 * SZREG(sp)
    REG_L   a1, 5 * SZREG(sp)
    REG_L   a2, 6 * SZREG(sp)
    REG_L   a3, 7 * SZREG(sp)
    REG_L   a4, 8 * SZREG(sp)
    REG_L   a5, 9 * SZREG(sp)
    REG_L   a6, 10 * SZREG(sp)
    REG_L   a7, 11 * SZREG(sp)
    REG_L   t3, 12 * SZREG(sp)
    REG_L   t4, 13 * SZREG(sp)
    REG_L   t5, 14 * SZREG(sp)
    REG_L   t6, 15 * SZREG(sp)
    addi    sp, sp, FRAME
.endm

    .text
    .align  2
m_trap:
    SAVE
    csrr    a0, mcause
    csrr    a1, mepc
    li      a2, 0
    call    riscv_irq_trap
    RESTORE
    mret

    .align  2
s_trap:
    SAVE
    csrr    a0, scause
    csrr    a1, sepc
    li      a2, 1
    call    riscv_irq_trap
    RESTORE
    sret

// drop_to_supervisor(entry, stack_top): supervisor level may reach all memory (PMP entry 0, NAPOT over everything)
// and read the time; its external and software interrupts are delegated to it; its traps go to s_trap. Exceptions stay at machine
// level (m_trap reports them).
    .global drop_to_supervisor
drop_to_supervisor:
    li      t0, -1
    csrw    pmpaddr0, t0
    li      t0, 0x1f                // NAPOT, R, W, X
    csrw    pmpcfg0, t0
    csrw    satp, zero
    li      t0, 7
    csrw    mcounteren, t0
    li      t0, (1 << 9) | (1 << 1) // Supervisor external and software interrupts
    csrw    mideleg, t0
    csrw    medeleg, zero
    la      t0, s_trap
    csrw    stvec, t0
    li      t0, (3 << 11)           // MPP = S
    csrc    mstatus, t0
    li      t0, (1 << 11)
    csrs    mstatus, t0
    csrw    mepc, a0
    mv      sp, a1
    mret
