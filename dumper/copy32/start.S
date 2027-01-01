// SPDX-License-Identifier: MIT
// The NSO's header and where the program starts. Nothing in it is compressed or hashed.
    .section .header, "a"
    .ascii "NSO0"
    .word 0, 0, 0
    .word 0x100, 0, __text_size, 0x100
    .word 0x100 + __rodata_at, __rodata_at, __rodata_size, 1
    .word 0x100 + __data_at, __data_at, __data_size, __bss_size
    .ascii "nsd-dump copy32"
    .zero 0x60 - 0x4F
    .word __text_size, __rodata_size, __data_size
    .zero 0x100 - 0x6C

    .section .start, "ax"
    .arm
    b start
    .word __module - 0x10000
start:
    bl copy32
1:  svc 0x07  // ExitProcess
    b 1b

    .section .rodata.module, "a"
    .word 0, 6
    .asciz "copy32"
    .balign 4
    .globl __module
__module:
    .ascii "MOD0"
    .word __dynamic - __module, __bss_start - __module, __bss_end - __module, 0, 0, 0

    .section .data.dynamic, "aw"
    .balign 8
__dynamic:
    .word 0, 0
