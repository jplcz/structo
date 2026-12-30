// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// i386 and x86-64 entry of a test kernel for QEMU, as a PVH guest: `qemu-system-x86_64 -kernel` starts it in 32-bit
// protected mode without paging. The first GiB is mapped to itself, and the 4 MiB with the I/O APIC and the local APIC,
// the first 4 MiB of q35's PCI configuration space, and the last 4 MiB, with flash memory; an access to anything else faults. Every exception and interrupt saves all
// registers as a structo::debug::x86_64_frame or i386_frame and calls trap(vector, frame).

#if defined(__x86_64__)
#define PTR .quad
#define CODE 0x18
#else
#define PTR .long
#define CODE 0x08
#endif
#define DATA 0x10

    .section .note.pvh, "a", @note
    .long   4, 2f - 1f, 18              // XEN_ELFNOTE_PHYS32_ENTRY
    .asciz  "Xen"
1:  PTR     _start
2:

    .section .text.boot, "ax"
    .code32
    .global _start
_start:
    cli
    cld
    mov     $__bss_start, %edi
    mov     $__bss_end, %ecx
    sub     %edi, %ecx
    xor     %eax, %eax
    rep stosb
#if defined(__x86_64__)
    movl    $(pdpt + 3), pml4
    movl    $(pd_low + 3), pdpt
    movl    $(pd_pci + 3), pdpt + 2 * 8
    movl    $(pd_high + 3), pdpt + 3 * 8
    mov     $pd_low, %edi
    mov     $0x83, %eax                 // present, writable, 2 MiB
1:  mov     %eax, (%edi)
    add     $8, %edi
    add     $0x200000, %eax
    cmp     $(pd_low + 4096), %edi
    jne     1b
    movl    $0xB000009B, pd_pci + 384 * 8 // not cached
    movl    $0xB020009B, pd_pci + 385 * 8
    movl    $0xFEC0009B, pd_high + 502 * 8
    movl    $0xFEE0009B, pd_high + 503 * 8
    movl    $0xFFC0009B, pd_high + 510 * 8
    movl    $0xFFE0009B, pd_high + 511 * 8
#else
    mov     $page_directory, %edi
    mov     $0x83, %eax                 // present, writable, 4 MiB
1:  mov     %eax, (%edi)
    add     $4, %edi
    add     $0x400000, %eax
    cmp     $(page_directory + 256 * 4), %edi
    jne     1b
    movl    $0xB000009B, page_directory + 704 * 4  // not cached
    movl    $0xFEC0009B, page_directory + 1019 * 4
    movl    $0xFFC0009B, page_directory + 1023 * 4
#endif
    mov     $__stack_top, %esp
    mov     $first_cpu, %ebx
    jmp     enter

// Both CPUs: esp and, in ebx, where to go on.
enter:
    lgdt    gdt_pointer
#if defined(__x86_64__)
    mov     $0x20, %eax                 // CR4.PAE
    mov     %eax, %cr4
    mov     $pml4, %eax
    mov     %eax, %cr3
    mov     $0xC0000080, %ecx           // EFER.LME
    rdmsr
    or      $0x100, %eax
    wrmsr
#else
    mov     $0x10, %eax                 // CR4.PSE
    mov     %eax, %cr4
    mov     $page_directory, %eax
    mov     %eax, %cr3
#endif
    mov     $0x80010011, %eax           // CR0: PG, WP, ET, PE
    mov     %eax, %cr0
    ljmp    $CODE, $3f
#if defined(__x86_64__)
    .code64
#endif
3:  mov     $DATA, %eax
    mov     %eax, %ds
    mov     %eax, %es
    mov     %eax, %ss
    xor     %eax, %eax
    mov     %eax, %fs
    mov     %eax, %gs
    xor     %ebp, %ebp
#if defined(__x86_64__)
    mov     %esp, %esp
    mov     %ebx, %ebx
    jmp     *%rbx
#else
    jmp     *%ebx
#endif

first_cpu:
    call    run_init_array
    call    kernel_main
4:  hlt
    jmp     4b
other_cpu:
    call    second_main
5:  hlt
    jmp     5b

// Where the second CPU starts, in real mode; copied to a page below 1 MiB.
    .global second_start
    .global second_start_end
    .code16
second_start:
    cli
    mov     %cs, %ax
    mov     %ax, %ds
    lgdtl   (real_gdt_pointer - second_start)
    mov     $1, %eax
    mov     %eax, %cr0
    ljmpl   $0x08, $second_32
real_gdt_pointer:
    .word   gdt_end - gdt - 1
    .long   gdt
second_start_end:
    .code32
second_32:
    mov     $DATA, %eax
    mov     %eax, %ds
    mov     %eax, %es
    mov     %eax, %ss
    mov     $__irq_stack_top, %esp
    mov     $other_cpu, %ebx
    jmp     enter

    .section .rodata
    .balign 8
gdt:
    .quad   0
    .quad   0x00CF9B000000FFFF          // 0x08: 32-bit code
    .quad   0x00CF93000000FFFF          // 0x10: data
    .quad   0x00AF9B000000FFFF          // 0x18: 64-bit code
gdt_end:
gdt_pointer:
    .word   gdt_end - gdt - 1
    PTR     gdt

    .bss
    .balign 4096
#if defined(__x86_64__)
pml4:       .skip 4096
pdpt:       .skip 4096
pd_low:     .skip 4096
pd_pci:     .skip 4096
pd_high:    .skip 4096
#else
page_directory: .skip 4096
#endif

    .text
#if defined(__x86_64__)
    .code64
// bool probe_copy(void *to, const void *from, unsigned long n): false if there is no such memory. trap() sends a fault
// in here to probe_failed.
    .global probe_copy
    .global probe_failed
probe_copy:
    mov     %rdx, %rcx
    rep movsb
    mov     $1, %eax
    ret
probe_failed:
    xor     %eax, %eax
    ret

save:
    cld
    sub     $(24 * 8), %rsp
    mov     %rax, 0 * 8(%rsp)
    mov     %rbx, 1 * 8(%rsp)
    mov     %rcx, 2 * 8(%rsp)
    mov     %rdx, 3 * 8(%rsp)
    mov     %rsi, 4 * 8(%rsp)
    mov     %rdi, 5 * 8(%rsp)
    mov     %rbp, 6 * 8(%rsp)
    mov     %r8, 8 * 8(%rsp)
    mov     %r9, 9 * 8(%rsp)
    mov     %r10, 10 * 8(%rsp)
    mov     %r11, 11 * 8(%rsp)
    mov     %r12, 12 * 8(%rsp)
    mov     %r13, 13 * 8(%rsp)
    mov     %r14, 14 * 8(%rsp)
    mov     %r15, 15 * 8(%rsp)
    mov     26 * 8(%rsp), %rax          // above the frame: vector, error code, rip, cs, rflags, rsp, ss
    mov     %rax, 16 * 8(%rsp)
    mov     27 * 8(%rsp), %rax
    mov     %rax, 18 * 8(%rsp)
    mov     28 * 8(%rsp), %rax
    mov     %rax, 17 * 8(%rsp)
    mov     29 * 8(%rsp), %rax
    mov     %rax, 7 * 8(%rsp)
    mov     30 * 8(%rsp), %rax
    mov     %rax, 19 * 8(%rsp)
    mov     %ds, %eax
    mov     %rax, 20 * 8(%rsp)
    mov     %es, %eax
    mov     %rax, 21 * 8(%rsp)
    mov     %fs, %eax
    mov     %rax, 22 * 8(%rsp)
    mov     %gs, %eax
    mov     %rax, 23 * 8(%rsp)
    mov     24 * 8(%rsp), %rdi
    mov     %rsp, %rsi
    mov     %rsp, %rbx
    and     $-16, %rsp
    call    trap
    mov     %rbx, %rsp
    mov     16 * 8(%rsp), %rax
    mov     %rax, 26 * 8(%rsp)
    mov     17 * 8(%rsp), %rax
    mov     %rax, 28 * 8(%rsp)
    mov     7 * 8(%rsp), %rax
    mov     %rax, 29 * 8(%rsp)
    mov     0 * 8(%rsp), %rax
    mov     1 * 8(%rsp), %rbx
    mov     2 * 8(%rsp), %rcx
    mov     3 * 8(%rsp), %rdx
    mov     4 * 8(%rsp), %rsi
    mov     5 * 8(%rsp), %rdi
    mov     6 * 8(%rsp), %rbp
    mov     8 * 8(%rsp), %r8
    mov     9 * 8(%rsp), %r9
    mov     10 * 8(%rsp), %r10
    mov     11 * 8(%rsp), %r11
    mov     12 * 8(%rsp), %r12
    mov     13 * 8(%rsp), %r13
    mov     14 * 8(%rsp), %r14
    mov     15 * 8(%rsp), %r15
    add     $(26 * 8), %rsp
    iretq
#else
    .code32
    .global probe_copy
    .global probe_failed
probe_copy:
    push    %esi
    push    %edi
    mov     12(%esp), %edi
    mov     16(%esp), %esi
    mov     20(%esp), %ecx
    rep movsb
    pop     %edi
    pop     %esi
    mov     $1, %eax
    ret
probe_failed:
    pop     %edi
    pop     %esi
    xor     %eax, %eax
    ret

save:
    cld
    sub     $(16 * 4), %esp
    mov     %eax, 0 * 4(%esp)
    mov     %ecx, 1 * 4(%esp)
    mov     %edx, 2 * 4(%esp)
    mov     %ebx, 3 * 4(%esp)
    lea     21 * 4(%esp), %eax          // above the frame: vector, error code, eip, cs, eflags
    mov     %eax, 4 * 4(%esp)
    mov     %ebp, 5 * 4(%esp)
    mov     %esi, 6 * 4(%esp)
    mov     %edi, 7 * 4(%esp)
    mov     18 * 4(%esp), %eax
    mov     %eax, 8 * 4(%esp)
    mov     20 * 4(%esp), %eax
    mov     %eax, 9 * 4(%esp)
    mov     19 * 4(%esp), %eax
    mov     %eax, 10 * 4(%esp)
    mov     %ss, %eax
    mov     %eax, 11 * 4(%esp)
    mov     %ds, %eax
    mov     %eax, 12 * 4(%esp)
    mov     %es, %eax
    mov     %eax, 13 * 4(%esp)
    mov     %fs, %eax
    mov     %eax, 14 * 4(%esp)
    mov     %gs, %eax
    mov     %eax, 15 * 4(%esp)
    mov     %esp, %ebx
    mov     16 * 4(%esp), %eax
    and     $-16, %esp
    sub     $8, %esp
    push    %ebx
    push    %eax
    call    trap
    mov     %ebx, %esp                  // The stack pointer stays: this kernel has one stack per CPU.
    mov     8 * 4(%esp), %eax
    mov     %eax, 18 * 4(%esp)
    mov     9 * 4(%esp), %eax
    mov     %eax, 20 * 4(%esp)
    mov     0 * 4(%esp), %eax
    mov     1 * 4(%esp), %ecx
    mov     2 * 4(%esp), %edx
    mov     3 * 4(%esp), %ebx
    mov     5 * 4(%esp), %ebp
    mov     6 * 4(%esp), %esi
    mov     7 * 4(%esp), %edi
    add     $(18 * 4), %esp
    iret
#endif

// An entry for each of the 256 vectors, 16 bytes apart.
    .balign 16
    .global vectors
vectors:
    .set    vector, 0
    .rept   256
    .balign 16
    .if     !(vector == 8 || (vector >= 10 && vector <= 14) || vector == 17 || vector == 21 || vector == 29 || vector == 30)
    push    $0
    .endif
#if defined(__x86_64__)
    pushq   $vector
#else
    pushl   $vector
#endif
    jmp     save
    .set    vector, vector + 1
    .endr

    .section .note.GNU-stack, "", @progbits
