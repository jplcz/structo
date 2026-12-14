// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// AArch32 entry, exception vectors and the Secure -> Non-secure SVC switch for the GIC test kernel.
//
// QEMU's virt board (qemu-system-arm) starts a bare ELF in SVC mode: Secure SVC, which is EL3, when the board has
// secure=on (ID_PFR1.Security != 0), Non-secure SVC otherwise. IRQ and FIQ through VBAR call
// gic_test_interrupt(0/1). With Security, the monitor (MVBAR) switches to Non-secure SVC on an SMC and takes FIQs
// (Secure Group 0) while the Non-secure world runs: gic_test_interrupt(2).

    .syntax unified
    .arch armv7ve
    .fpu vfpv3-d16
    .arch_extension sec

    .arm

    .section .text.boot, "ax"
    .global _start
_start:
    mrc     p15, 0, r0, c0, c0, 5       // MPIDR
    ands    r0, r0, #0xff
    beq     1f
0:  wfe                                 // Only CPU 0 runs the test.
    b       0b
1:  cps     #0x12                       // IRQ
    ldr     sp, =__irq_stack_top
    cps     #0x11                       // FIQ
    ldr     sp, =__fiq_stack_top
    cps     #0x17                       // Abort
    ldr     sp, =__abt_stack_top
    cps     #0x1b                       // Undefined
    ldr     sp, =__abt_stack_top
    mrc     p15, 0, r0, c0, c1, 1       // ID_PFR1: Security in [7:4]
    tst     r0, #0xf0
    beq     2f
    cps     #0x16                       // Monitor
    ldr     sp, =__mon_stack_top
    ldr     r1, =monitor_vectors
    mcr     p15, 0, r1, c12, c0, 1      // MVBAR
    mrc     p15, 0, r0, c1, c1, 2       // NSACR: the Non-secure world may use CP10/CP11 (VFP)
    orr     r0, r0, #(3 << 10)
    mcr     p15, 0, r0, c1, c1, 2
2:  cps     #0x13                       // SVC
    ldr     sp, =__stack_top
    bl      enable_vfp
    bl      set_vectors
    ldr     r0, =__bss_start
    ldr     r1, =__bss_end
    mov     r2, #0
3:  cmp     r0, r1
    strlo   r2, [r0], #4
    blo     3b
    bl      run_init_array
    bl      test_main
4:  wfi
    b       4b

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

// void drop_to_non_secure(void (*entry)(), void *stack_top): SMC to the monitor, which returns to Non-secure SVC.
    .text
    .global drop_to_non_secure
drop_to_non_secure:
    smc     #0
1:  b       1b

    .global non_secure_entry
non_secure_entry:
    cps     #0x12                       // The mode stacks are shared by both worlds: set them again.
    ldr     sp, =__irq_stack_top
    cps     #0x11
    ldr     sp, =__fiq_stack_top
    cps     #0x17
    ldr     sp, =__abt_stack_top
    cps     #0x1b
    ldr     sp, =__abt_stack_top
    cps     #0x13                       // SVC: its stack pointer was set by the monitor.
    bl      enable_vfp
    bl      set_vectors
    bl      test_non_secure_main
1:  wfi
    b       1b

// Saves what a call may change (core registers, an even count for 8-byte stack alignment; d0-d7 and FPSCR),
// calls, returns.
.macro irq_entry kind
    sub     lr, lr, #4
    push    {r0-r5, r12, lr}
    vmrs    r4, fpscr
    vpush   {d0-d7}
    push    {r4, r5}
    mov     r0, #\kind
    bl      gic_test_interrupt
    pop     {r4, r5}
    vpop    {d0-d7}
    vmsr    fpscr, r4
    pop     {r0-r5, r12, lr}
    movs    pc, lr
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
    cps     #0x13
    bl      gic_test_fault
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

// SMC from Secure SVC (r0 = Non-secure entry, r1 = its stack): SCR NS, FIQ to Monitor, F and A maskable from
// Non-secure (FW, AW); IRQs stay with the Non-secure world. The SVC stack pointer is shared by both worlds; it is
// set by visiting SVC mode (still Secure here), since the banked-register MSR needs the Virtualization Extensions.
monitor_smc:
    cps     #0x13
    mov     sp, r1
    cps     #0x16
    mov     r2, #((1 << 0) | (1 << 2) | (1 << 4) | (1 << 5))
    mcr     p15, 0, r2, c1, c1, 0       // SCR
    isb
    mov     lr, r0
    ldr     r3, =0x1d3                  // SVC, A, I and F masked (not an ARM immediate)
    msr     spsr_cxsf, r3
    movs    pc, lr

monitor_irq:
    irq_entry 2
monitor_fiq:
    irq_entry 2
