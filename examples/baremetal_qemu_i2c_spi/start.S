// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Entry on one CPU of any of the boards, without interrupts, caches or an MMU. An exception ends the test.

#if defined(__aarch64__)
    .section .text.boot, "ax"
    .global _start
_start:
    ldr     x0, =__stack_top
    mov     sp, x0
    bl      run_init_array
    bl      kernel_main
    .ltorg
#elif defined(__arm__)
    .section .text.boot, "ax"
    .arm
    .global _start
_start:
    ldr     sp, =__stack_top
    bl      run_init_array
    bl      kernel_main
    .global raise                       // libgcc calls it for a division by zero
raise:
    b       raise
    .ltorg
#else
    .section .text.boot, "ax"
    .global _start
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    csrw    mie, zero
    csrr    t0, mhartid
    beqz    t0, 2f
1:  wfi                                 // the other harts
    j       1b
2:  la      sp, __stack_top
    call    run_init_array
    call    kernel_main
#endif
