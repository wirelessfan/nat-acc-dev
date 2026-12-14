ENTRY(_start)
MEMORY
{
    CODE (rx) : ORIGIN = DEFINED(board_silicon) ? 0x00200000 : 0x00000000,
                LENGTH = DEFINED(board_silicon) ? 32K : 64K
    DATA (rw) : ORIGIN = DEFINED(board_silicon) ? 0x00208000 : 0x1000A000,
                LENGTH = DEFINED(board_silicon) ? 8K : 24K
}
SECTIONS
{
    .text : {
        KEEP(*(.boot))
        *(.text .text.*)
        *(.rodata .rodata.* .srodata*)
    } > CODE
    .data : {
        __data_start = .;
        *(.data .data.* .sdata*)
        __data_end = .;
    } > DATA AT > CODE
    __data_load = LOADADDR(.data);
    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.* .sbss* COMMON)
        __bss_end = .;
    } > DATA
    __stack_top = ORIGIN(DATA) + LENGTH(DATA);
    ASSERT(. + 1024 <= __stack_top, "N22 calibration ELF requires at least 1 KiB stack")
}
