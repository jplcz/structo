/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * A test kernel at 1 MiB of a PC's memory, with a stack for each of two CPUs. The note tells QEMU where to start it.
 */

ENTRY(_start)

PHDRS
{
    load PT_LOAD FLAGS(7);
    note PT_NOTE FLAGS(4);
}

SECTIONS
{
    . = 0x100000;

    .note.pvh : { KEEP(*(.note.pvh)) } :load :note
    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    } :load
    .rodata : { *(.rodata .rodata.*) }
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    }
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    .stacks (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
        . += 0x4000;
        __irq_stack_top = .;
    }
    /DISCARD/ : { *(.fini_array*) *(.comment) *(.note*) *(.eh_frame*) }
}
