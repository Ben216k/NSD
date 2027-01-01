/* The addresses don't matter, as the code works anywhere. Offsets in the NSO are from 0x10000, and its header is before that. */
ENTRY(copy32)
SECTIONS {
    .header 0xFF00 : { KEEP(*(.header)) }
    .text 0x10000 : { KEEP(*(.start)) *(.text .text.*) }
    __text_size = SIZEOF(.text);
    .rodata ALIGN(0x1000) : { KEEP(*(.rodata.module)) *(.rodata .rodata.* .got .got.*) }
    __rodata_at = ADDR(.rodata) - 0x10000;
    __rodata_size = SIZEOF(.rodata);
    .data ALIGN(0x1000) : { KEEP(*(.data.dynamic)) *(.data .data.*) . = ALIGN(16); }
    __data_at = ADDR(.data) - 0x10000;
    __data_size = SIZEOF(.data);
    .bss ALIGN(16) (NOLOAD) : { __bss_start = .; *(.bss .bss.* COMMON) . = ALIGN(0x1000); __bss_end = .; }
    __bss_size = __bss_end - __data_at - 0x10000 - __data_size;
    /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) }
}
