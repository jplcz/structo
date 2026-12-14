// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// AArch64 entry, exception vectors and the exception-level changes of the generic timer test kernel.
//
// QEMU's virt board starts a bare ELF at EL3 (secure=on), EL2 (virtualization=on) or EL1. One vector table serves
// VBAR_EL3, VBAR_EL2 and VBAR_EL1:
// - IRQ/FIQ at the current level call timer_test_interrupt(0/1); an FIQ from a lower level (the Secure timer's
//   Group 0 interrupt, taken by EL3 while a lower level runs) calls timer_test_interrupt(2);
// - a synchronous exception from a lower level (SMC, HVC, a trapped timer register access) calls
//   timer_test_lower_sync(), which may change the return address or carry on at this level for good;
// - anything else is a fault.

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
    // Lower levels are AArch64 (RW); Group 0 FIQs are taken at EL3 (FIQ).
    ldr     x2, =((1 << 10) | (1 << 2))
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

    .text
// void enter_secure_el1(void (*entry)(), void *stack_top): EL3 -> Secure EL1h, interrupts masked. SCR_EL3 keeps
// ST (whether Secure EL1 may use the Secure physical timer), with RW and FIQ; NS clear.
    .global enter_secure_el1
enter_secure_el1:
    msr     sp_el1, x1
    msr     elr_el3, x0
    mov     x2, #0x3c5
    msr     spsr_el3, x2
    mrs     x3, scr_el3
    and     x3, x3, #(1 << 11)
    mov     x4, #((1 << 10) | (1 << 2))
    orr     x3, x3, x4
    msr     scr_el3, x3
    isb
    eret

// void enter_el2(void (*entry)(), void *stack_top): EL3 -> Non-secure EL2h, interrupts masked. SCR_EL3: NS, HCE
// (HVC), RW, FIQ (Group 0 still reaches EL3), ST kept.
    .global enter_el2
enter_el2:
    msr     sp_el2, x1
    msr     elr_el3, x0
    mov     x2, #0x3c9
    msr     spsr_el3, x2
    mrs     x3, scr_el3
    and     x3, x3, #(1 << 11)
    ldr     x4, =((1 << 10) | (1 << 8) | (1 << 2) | (1 << 0))
    orr     x3, x3, x4
    msr     scr_el3, x3
    isb
    eret

// void enter_el1_from_el3(void (*entry)(), void *stack_top): EL3 -> Non-secure EL1h (no EL2), interrupts masked.
    .global enter_el1_from_el3
enter_el1_from_el3:
    msr     sp_el1, x1
    msr     elr_el3, x0
    mov     x2, #0x3c5
    msr     spsr_el3, x2
    mrs     x3, scr_el3
    and     x3, x3, #(1 << 11)
    ldr     x4, =((1 << 10) | (1 << 2) | (1 << 0))
    orr     x3, x3, x4
    msr     scr_el3, x3
    isb
    eret

// void enter_el1(void (*entry)(), void *stack_top): EL2 -> EL1h, interrupts masked (HCR_EL2 set by the caller).
    .global enter_el1
enter_el1:
    msr     sp_el1, x1
    msr     elr_el2, x0
    mov     x2, #0x3c5
    msr     spsr_el2, x2
    isb
    eret

// Each level's entry: its vector base, then the C++ side.
.macro level_entry vbar, fn
    adr     x1, vectors
    msr     \vbar, x1
    isb
    bl      \fn
1:  wfi
    b       1b
.endm
    .global secure_el1_entry
secure_el1_entry:
    level_entry vbar_el1, secure_el1_main
    .global el2_entry
el2_entry:
    level_entry vbar_el2, el2_main
    .global el1_entry
el1_entry:
    level_entry vbar_el1, el1_main

// x0..x18, x29, x30 are what a call may change; save them, call, restore, return.
.macro call_entry fn, kind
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
    bl      \fn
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
    call_entry timer_test_interrupt, 0  //      IRQ
    .balign 128
    call_entry timer_test_interrupt, 1  //      FIQ
    .balign 128
    fault_entry 7           //                  SError
    .balign 128
    call_entry timer_test_lower_sync, 0 // Lower EL, AArch64: sync (SMC, HVC, trapped accesses)
    .balign 128
    call_entry timer_test_interrupt, 2  //                    IRQ
    .balign 128
    call_entry timer_test_interrupt, 2  //                    FIQ: Group 0 while a lower level runs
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
    mrs     x2, esr_el3
    b       3f
1:  cmp     x2, #(2 << 2)
    b.ne    2f
    mrs     x1, elr_el2
    mrs     x2, esr_el2
    b       3f
2:  mrs     x1, elr_el1
    mrs     x2, esr_el1
3:  bl      timer_test_fault
4:  wfi
    b       4b
