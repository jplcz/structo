// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// AArch64 entry, exception vectors and the EL3 -> Non-secure EL1 drop for the GIC test kernel.
//
// QEMU's virt board starts a bare ELF at EL3 with secure=on and at EL1 without. The same vector table serves
// VBAR_EL3 and VBAR_EL1: IRQ/FIQ from the current EL (SPx) and FIQ from a lower EL (a Secure Group 0 interrupt
// taken to EL3 while the Non-secure world runs) call gic_test_interrupt(kind); anything else is a fault.

    .section .text.boot, "ax"
    .global _start
_start:
    mrs     x0, mpidr_el1
    and     x0, x0, #0xff
    cbz     x0, 1f
0:  wfe                             // Only CPU 0 runs the test.
    b       0b
1:  ldr     x0, =__stack_top
    mov     sp, x0
    adr     x1, vectors
    mrs     x0, CurrentEL
    lsr     x0, x0, #2
    cmp     x0, #3
    b.ne    2f
    msr     vbar_el3, x1
    // Secure phase: lower ELs are AArch64 (RW); IRQs and FIQs are taken at EL3 itself (IRQ, FIQ).
    ldr     x2, =((1 << 10) | (1 << 2) | (1 << 1))
    msr     scr_el3, x2
    b       3f
2:  cmp     x0, #2
    b.ne    4f
    msr     vbar_el2, x1
    b       3f
4:  msr     vbar_el1, x1
3:  isb
    ldr     x0, =__bss_start
    ldr     x1, =__bss_end
5:  cmp     x0, x1
    b.hs    6f
    str     xzr, [x0], #8
    b       5b
6:  bl      run_init_array
    bl      test_main
7:  wfi
    b       7b

// void drop_to_non_secure(void (*entry)(), void *stack_top): EL3 -> Non-secure EL1h, interrupts masked.
// SCR_EL3: NS, RW, FIQ (Secure Group 0 still reaches EL3); IRQs go to EL1.
    .text
    .global drop_to_non_secure
drop_to_non_secure:
    msr     sp_el1, x1
    msr     elr_el3, x0
    mov     x2, #0x3c5
    msr     spsr_el3, x2
    ldr     x3, =((1 << 10) | (1 << 2) | (1 << 0))
    msr     scr_el3, x3
    isb
    eret

// Non-secure EL1 entry: its own vector base, then the C++ side.
    .global non_secure_entry
non_secure_entry:
    adr     x1, vectors
    msr     vbar_el1, x1
    isb
    bl      test_non_secure_main
1:  wfi
    b       1b

// x0..x18, x29, x30 are what a call may change; save them, call, restore, return.
.macro irq_entry kind
    sub     sp, sp, #(22 * 8)
    stp     x0, x1, [sp, #(0 * 8)]
    stp     x2, x3, [sp, #(2 * 8)]
    stp     x4, x5, [sp, #(4 * 8)]
    stp     x6, x7, [sp, #(6 * 8)]
    stp     x8, x9, [sp, #(8 * 8)]
    stp     x10, x11, [sp, #(10 * 8)]
    stp     x12, x13, [sp, #(12 * 8)]
    stp     x14, x15, [sp, #(14 * 8)]
    stp     x16, x17, [sp, #(16 * 8)]
    stp     x18, x29, [sp, #(18 * 8)]
    str     x30, [sp, #(20 * 8)]
    mov     x0, #\kind
    bl      gic_test_interrupt
    ldp     x0, x1, [sp, #(0 * 8)]
    ldp     x2, x3, [sp, #(2 * 8)]
    ldp     x4, x5, [sp, #(4 * 8)]
    ldp     x6, x7, [sp, #(6 * 8)]
    ldp     x8, x9, [sp, #(8 * 8)]
    ldp     x10, x11, [sp, #(10 * 8)]
    ldp     x12, x13, [sp, #(12 * 8)]
    ldp     x14, x15, [sp, #(14 * 8)]
    ldp     x16, x17, [sp, #(16 * 8)]
    ldp     x18, x29, [sp, #(18 * 8)]
    ldr     x30, [sp, #(20 * 8)]
    add     sp, sp, #(22 * 8)
    eret
.endm

.macro fault_entry index
    mov     x0, #\index
    b       fault_common
.endm

    .balign 2048
vectors:
    .balign 128
    fault_entry 0           // Current EL, SP0: sync
    .balign 128
    fault_entry 1           //                  IRQ
    .balign 128
    fault_entry 2           //                  FIQ
    .balign 128
    fault_entry 3           //                  SError
    .balign 128
    fault_entry 4           // Current EL, SPx: sync
    .balign 128
    irq_entry 0             //                  IRQ
    .balign 128
    irq_entry 1             //                  FIQ
    .balign 128
    fault_entry 7           //                  SError
    .balign 128
    fault_entry 8           // Lower EL, AArch64: sync
    .balign 128
    irq_entry 2             //                    IRQ (not routed here; handled like FIQ if it were)
    .balign 128
    irq_entry 2             //                    FIQ: Secure Group 0 while Non-secure runs
    .balign 128
    fault_entry 11          //                    SError
    .balign 128
    fault_entry 12          // Lower EL, AArch32
    .balign 128
    fault_entry 13
    .balign 128
    fault_entry 14
    .balign 128
    fault_entry 15

fault_common:                           // x0 = vector index, x1 = the faulting address (ELR of this EL)
    mrs     x2, CurrentEL
    cmp     x2, #(3 << 2)
    b.ne    1f
    mrs     x1, elr_el3
    b       2f
1:  mrs     x1, elr_el1
2:  bl      gic_test_fault
3:  wfi
    b       3b
