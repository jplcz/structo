// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// 32-bit Arm entry of the test kernels, in SVC mode as QEMU's virt board starts them, and exceptions that save every
// register as a structo::debug::arm_frame. All code is A32 and runs in SVC mode.

    .syntax unified
    .arch armv7-a
    .arch_extension virt
    .arm

    .section .text.boot, "ax"
    .global _start
_start:
    cpsid   if
    ldr     sp, =__stack_top
    bl      set_vectors
    ldr     r0, =__bss_start
    ldr     r1, =__bss_end
    mov     r2, #0
1:  cmp     r0, r1
    strlo   r2, [r0], #4
    blo     1b
    mov     fp, #0
    bl      run_init_array
    bl      kernel_main
2:  wfi
    b       2b

// Where PSCI starts the second CPU.
    .global second_start
second_start:
    cpsid   if
    ldr     sp, =__irq_stack_top
    bl      set_vectors
    mov     fp, #0
    bl      second_main
3:  wfi
    b       3b

set_vectors:
    ldr     r0, =vectors
    mcr     p15, 0, r0, c12, c0, 0      // VBAR
    mrc     p15, 0, r0, c1, c0, 0
    bic     r0, r0, #(1 << 13)          // SCTLR.V
    mcr     p15, 0, r0, c1, c0, 0
    isb
    bx      lr

// bool probe_copy(void *to, const void *from, unsigned long n): false if there is no such memory. trap() sends a fault
// in here to probe_failed.
    .global probe_copy
    .global probe_failed
probe_copy:
    cmp     r2, #0
    beq     5f
4:  ldrb    r3, [r1], #1
    strb    r3, [r0], #1
    subs    r2, r2, #1
    bne     4b
5:  mov     r0, #1
    bx      lr
probe_failed:
    mov     r0, #0
    bx      lr

// What libgcc calls for a division by zero.
    .global raise
raise:
    udf     #0

// To the interrupted instruction, and onto the stack of SVC mode: pc and cpsr first, then what is below them.
.macro entry kind, back
    sub     lr, lr, #\back
    srsdb   sp!, #0x13
    cps     #0x13
    sub     sp, sp, #8
    push    {r0-r12}
    mov     r0, #\kind
    b       save
.endm

    .balign 32
vectors:
    b       .                           // Reset
    b       undefined
    b       .                           // SVC: would lose lr of the code that made it
    b       prefetch_abort
    b       data_abort
    b       .
    b       irq
    b       .                           // FIQ
undefined:
    entry   1, 4
prefetch_abort:
    entry   3, 4
data_abort:
    entry   4, 8
irq:
    entry   6, 4

save:
    add     r1, sp, #(17 * 4)
    str     r1, [sp, #(13 * 4)]
    str     lr, [sp, #(14 * 4)]
    mov     r1, sp
    mov     r4, sp
    bic     sp, sp, #7
    bl      trap                        // trap(kind, frame)
    mov     sp, r4                      // The stack pointer stays: this kernel has one stack per CPU.
    clrex
    ldr     lr, [sp, #(14 * 4)]
    pop     {r0-r12}
    add     sp, sp, #8
    rfeia   sp!
