/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The test kernel at LOAD_ADDRESS, which CMakeLists.txt sets for each board.
 */

ENTRY(_start)

SECTIONS
{
    . = LOAD_ADDRESS;

    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
    .ARM.exidx : { *(.ARM.exidx*) }
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    }
    .data : {
        *(.data .data.*)
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
    }
    .bss : ALIGN(16) { *(.sbss .sbss.* .bss .bss.* COMMON) }    /* QEMU's loader clears it */
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
    }
    /DISCARD/ : { *(.fini_array*) *(.comment) *(.note*) *(.eh_frame*) *(.riscv.attributes) }
}
