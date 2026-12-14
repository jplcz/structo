// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// AArch32 entry, exception vectors and the mode changes of the generic timer test kernel.
//
// QEMU's virt board (qemu-system-arm) starts a bare ELF in Secure SVC (EL3, with secure=on), in Hyp mode (EL2,
// with virtualization=on only) or in SVC. The levels the test visits:
// - Secure SVC: vectors at VBAR (IRQ/FIQ: timer_test_interrupt(0/1)); an SMC goes to the monitor (MVBAR), which
//   enters Hyp mode or Non-secure SVC and keeps taking FIQs (Group 0) underneath: timer_test_interrupt(2).
// - Hyp mode: vectors at HVBAR. Its own IRQs call timer_test_interrupt(0); an HVC or a trapped access from
//   Non-secure SVC arrives at the Hyp trap entry and calls timer_test_lower_sync(0).
// - Non-secure SVC: vectors at VBAR.

    .syntax unified
    .arch armv7ve
    .fpu vfpv3-d16
    .arch_extension sec
    .arch_extension virt

    .arm

    .section .text.boot, "ax"
    .global _start
_start:
    mrc     p15, 0, r0, c0, c0, 5       // MPIDR
    ands    r0, r0, #0xff
    beq     1f
0:  wfe                                 // Only CPU 0 runs the test.
    b       0b
1:  mrs     r0, cpsr
    and     r0, r0, #0x1f
    cmp     r0, #0x1a                   // Booted in Hyp mode: only its own stack and vectors.
    bne     2f
    ldr     sp, =__stack_top
    ldr     r0, =hyp_vectors
    mcr     p15, 4, r0, c12, c0, 0      // HVBAR
    b       4f
2:  bl      set_mode_stacks
    mrc     p15, 0, r0, c0, c1, 1       // ID_PFR1: Security in [7:4]
    tst     r0, #0xf0
    beq     3f
    cps     #0x16                       // Monitor
    ldr     sp, =__mon_stack_top
    ldr     r1, =monitor_vectors
    mcr     p15, 0, r1, c12, c0, 1      // MVBAR
    mrc     p15, 0, r0, c1, c1, 2       // NSACR: the Non-secure world may use CP10/CP11 (VFP)
    orr     r0, r0, #(3 << 10)
    mcr     p15, 0, r0, c1, c1, 2
3:  cps     #0x13                       // SVC
    ldr     sp, =__stack_top
    bl      set_vectors
4:  bl      enable_vfp
    ldr     r0, =__bss_start
    ldr     r1, =__bss_end
    mov     r2, #0
5:  cmp     r0, r1
    strlo   r2, [r0], #4
    blo     5b
    bl      run_init_array
    bl      test_main
6:  wfi
    b       6b

// The IRQ, FIQ, Abort and Undefined mode stacks (shared by both worlds), from SVC.
set_mode_stacks:
    cps     #0x12
    ldr     sp, =__irq_stack_top
    cps     #0x11
    ldr     sp, =__fiq_stack_top
    cps     #0x17
    ldr     sp, =__abt_stack_top
    cps     #0x1b
    ldr     sp, =__abt_stack_top
    cps     #0x13
    bx      lr

// CPACR: full access to CP10/CP11; FPEXC.EN. The compiler may use VFP registers anywhere.
enable_vfp:
    mrc     p15, 0, r0, c1, c0, 2
    orr     r0, r0, #(0xf << 20)
    mcr     p15, 0, r0, c1, c0, 2
    isb
    mov     r0, #(1 << 30)
    vmsr    fpexc, r0
    bx      lr

// VBAR for the current Security state, with SCTLR.V cleared so it is used.
set_vectors:
    ldr     r0, =vectors
    mcr     p15, 0, r0, c12, c0, 0      // VBAR
    mrc     p15, 0, r0, c1, c0, 0
    bic     r0, r0, #(1 << 13)
    mcr     p15, 0, r0, c1, c0, 0
    isb
    bx      lr

    .text
// void leave_secure(void (*entry)(), void *stack_top, unsigned mode): Secure SVC -> Non-secure @mode (Hyp 0x1a or
// SVC 0x13) through the monitor.
    .global leave_secure
leave_secure:
    smc     #0
1:  b       1b

// void enter_el1(void (*entry)(), void *stack_top): Hyp -> Non-secure SVC, interrupts masked; the entry sets its
// stack from r1.
    .global enter_el1
enter_el1:
    msr     elr_hyp, r0
    ldr     r3, =0x1d3
    msr     spsr_hyp, r3
    eret

    .global el2_entry
el2_entry:
    mov     sp, r1
    ldr     r0, =hyp_vectors
    mcr     p15, 4, r0, c12, c0, 0      // HVBAR
    bl      enable_vfp
    bl      el2_main
1:  wfi
    b       1b

    .global el1_entry
el1_entry:
    mov     sp, r1
    bl      set_mode_stacks
    bl      enable_vfp
    bl      set_vectors
    bl      el1_main
1:  wfi
    b       1b

// Saves what a call may change (core registers, an even count for 8-byte stack alignment; d0-d7 and FPSCR), calls
// fn(kind), restores. PL1 modes: lr is the banked return address.
.macro irq_entry kind
    sub     lr, lr, #4
    push    {r0-r5, r12, lr}
    vmrs    r4, fpscr
    vpush   {d0-d7}
    push    {r4, r5}
    mov     r0, #\kind
    bl      timer_test_interrupt
    pop     {r4, r5}
    vpop    {d0-d7}
    vmsr    fpscr, r4
    pop     {r0-r5, r12, lr}
    movs    pc, lr
.endm
// The monitor's: as irq_entry, in the Secure state (SCR.NS clear, so that the CP15 registers the handler uses, such
// as CNTP_*, are the Secure instances), SCR restored on the way out. r5 (callee-saved) keeps SCR across the call.
.macro monitor_entry kind
    sub     lr, lr, #4
    push    {r0-r5, r12, lr}
    mrc     p15, 0, r5, c1, c1, 0       // SCR
    bic     r4, r5, #1
    mcr     p15, 0, r4, c1, c1, 0
    isb
    vmrs    r4, fpscr
    vpush   {d0-d7}
    push    {r4, r5}
    mov     r0, #\kind
    bl      timer_test_interrupt
    pop     {r4, r5}
    vpop    {d0-d7}
    vmsr    fpscr, r4
    mcr     p15, 0, r5, c1, c1, 0
    isb
    pop     {r0-r5, r12, lr}
    movs    pc, lr
.endm
// Hyp mode: lr is not banked (it is the interrupted code's) and the return address is ELR_hyp.
.macro hyp_call_entry fn, kind
    push    {r0-r5, r12, lr}
    vmrs    r4, fpscr
    vpush   {d0-d7}
    push    {r4, r5}
    mov     r0, #\kind
    bl      \fn
    pop     {r4, r5}
    vpop    {d0-d7}
    vmsr    fpscr, r4
    pop     {r0-r5, r12, lr}
    eret
.endm

    .balign 32
vectors:
    b       .                           // Reset
    b       fault_undef
    b       fault_svc
    b       fault_pabt
    b       fault_dabt
    b       .
    b       irq_handler
    b       fiq_handler

irq_handler:
    irq_entry 0
fiq_handler:
    irq_entry 1

fault_undef:
    mov     r0, #1
    b       fault_common
fault_svc:
    mov     r0, #2
    b       fault_common
fault_pabt:
    mov     r0, #3
    b       fault_common
fault_dabt:
    mov     r0, #4
fault_common:
    mov     r1, lr
    mov     r2, #0
    cps     #0x13
    bl      timer_test_fault
1:  wfi
    b       1b

    .balign 32
hyp_vectors:
    b       .                           // Reset
    b       hyp_fault                   // Undefined in Hyp mode
    b       hyp_fault                   // HVC from Hyp mode
    b       hyp_fault                   // Prefetch abort
    b       hyp_fault                   // Data abort
    b       hyp_trap                    // Hyp trap: HVC or a trapped access from Non-secure PL1
    b       hyp_irq
    b       hyp_irq

hyp_trap:
    hyp_call_entry timer_test_lower_sync, 0
hyp_irq:
    hyp_call_entry timer_test_interrupt, 0
hyp_fault:
    mov     r0, #5
    mrs     r1, elr_hyp
    mrc     p15, 4, r2, c5, c2, 0       // HSR
    bl      timer_test_fault
1:  wfi
    b       1b

    .balign 32
monitor_vectors:
    b       .
    b       .
    b       monitor_smc
    b       .
    b       .
    b       .
    b       monitor_irq
    b       monitor_fiq

// SMC from Secure SVC (r0 = entry, r1 = the stack it sets, r2 = Hyp 0x1a or SVC 0x13): SCR NS, HCE (HVC), FIQ to Monitor,
// F and A maskable from Non-secure (FW, AW); IRQs stay with the Non-secure world.
// The entry sets its own stack from r1 (the banked MSR to SP_svc / SP_hyp needs the Virtualization Extensions).
monitor_smc:
    ldr     r3, =((1 << 0) | (1 << 2) | (1 << 4) | (1 << 5) | (1 << 8))
    mcr     p15, 0, r3, c1, c1, 0       // SCR
    isb
    mov     lr, r0
    orr     r3, r2, #0x1c0              // A, I and F masked
    msr     spsr_cxsf, r3
    movs    pc, lr

monitor_irq:
    monitor_entry 2
monitor_fiq:
    monitor_entry 2

// 64-bit unsigned division (the timer converts durations to ticks): __aeabi_uldivmod returns the quotient in r0:r1
// and the remainder in r2:r3; udivmod64 (runtime.cpp) does the work.
    .global __aeabi_uldivmod
__aeabi_uldivmod:
    push    {r4, lr}
    sub     sp, sp, #16
    add     r4, sp, #8
    str     r4, [sp]
    bl      udivmod64
    ldr     r2, [sp, #8]
    ldr     r3, [sp, #12]
    add     sp, sp, #16
    pop     {r4, pc}
