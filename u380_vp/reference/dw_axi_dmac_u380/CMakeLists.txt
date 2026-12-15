cmake_minimum_required(VERSION 3.16)

# DW AXI DMAC driver for the U380, in the bt project's
# Platform/Driver/Device/Bluewave/U380 slot (per-peripheral subdirectories:
# dma, hbs, irq, uart, ...). Register logic is the silicon-validated
# reference; platform glue is replaced with freestanding equivalents. The
# HyperRAM bandwidth probe lives in the test component
# (Platform/Components/dma), not here.
project(dw_dma C)

add_library(dw_dma STATIC
    src/dw_dma.c
)

target_include_directories(dw_dma PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/inc
)

target_compile_options(dw_dma PRIVATE
    -ffreestanding
    -fno-builtin
    -fdata-sections
    -ffunction-sections
    -O2
)
