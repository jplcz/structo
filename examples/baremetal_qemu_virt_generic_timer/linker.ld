/*
 * SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The generic timer test kernel in QEMU virt's RAM (from 0x4000'0000; QEMU puts the devicetree at its start), for both
 * AArch64 and AArch32. Stacks for the boot level, Secure EL1, EL2, EL1, the AArch32 exception modes and the monitor.
 */

ENTRY(_start)

SECTIONS
{
    . = 0x40100000;

    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }
    .rodata : { *(.rodata .rodata.*) }
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        __init_array_end = .;
    }
    .ARM.exidx : { *(.ARM.exidx*) }
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    .stacks (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
        . += 0x2000;
        __irq_stack_top = .;
        . += 0x2000;
        __fiq_stack_top = .;
        . += 0x1000;
        __abt_stack_top = .;
        . += 0x4000;
        __mon_stack_top = .;
        . += 0x4000;
        __secure_el1_stack_top = .;
        . += 0x4000;
        __el2_stack_top = .;
        . += 0x4000;
        __el1_stack_top = .;
    }
    /DISCARD/ : { *(.fini_array*) *(.comment) *(.note*) *(.eh_frame*) }
}
