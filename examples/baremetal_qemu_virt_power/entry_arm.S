// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Where PSCI starts the second CPU, AArch64 or AArch32: its first register has the top of its stack.

    .text
    .global second_entry
second_entry:
#if defined(__aarch64__)
    mov     sp, x0
#else
    .arm
    mov     sp, r0
#endif
    bl      second_main
1:  wfi
    b       1b
