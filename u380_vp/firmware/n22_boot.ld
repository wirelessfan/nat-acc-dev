ENTRY(_start)
MEMORY
{
    CODE (rx) : ORIGIN = DEFINED(natacc) ? 0 : 0x00200000, LENGTH = DEFINED(natacc) ? 64K : 32K
    DATA (rw) : ORIGIN = DEFINED(natacc) ? 0x10000000 : 0x00208000, LENGTH = DEFINED(natacc) ? 64K : 8K
}
SECTIONS
{
    .text : {
        KEEP(*(.boot))
        *(.text .text.*)
        *(.rodata .rodata.* .srodata*)
    } > CODE
    .data : { *(.data .data.* .sdata*) } > DATA
    .bss (NOLOAD) : { *(.bss .bss.* .sbss* COMMON) } > DATA
    __stack_top = ORIGIN(DATA) + LENGTH(DATA);
    ASSERT(. + 1024 <= __stack_top, "N22 requires 1 KiB stack")
}
