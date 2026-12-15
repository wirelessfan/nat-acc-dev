ENTRY(_start)
MEMORY
{
    CODE (rx) : ORIGIN = 0x00000000, LENGTH = 64K
    DATA (rw) : ORIGIN = 0x1000A000, LENGTH = 24K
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
        . = ALIGN(4);
        __bss_end = .;
    } > DATA
    __stack_top = ORIGIN(DATA) + LENGTH(DATA);
    ASSERT(. + 2048 <= __stack_top, "N22 UL firmware requires at least 2 KiB stack")
}
