/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * A program that the boot loader copies to PROGRAM_BASE and enters at its first byte. Its zeros are part of the file.
 */

ENTRY(program_main)

SECTIONS
{
    . = PROGRAM_BASE;

    .image : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.* .srodata .srodata.*)
        *(.data .data.* .sdata .sdata.*)
        . = ALIGN(16);
        *(.sbss .sbss.* .bss .bss.* COMMON)
        . = ALIGN(16);
        LONG(0)
    }
    /DISCARD/ : { *(.init_array*) *(.fini_array*) *(.comment) *(.note*) *(.eh_frame*) *(.ARM.exidx*) }
}

ASSERT(program_main == PROGRAM_BASE, "the program must begin with program_main")
