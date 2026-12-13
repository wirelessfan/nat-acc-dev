/* Supply the GNU ELF linker section boundaries VP++ uses for threaded dispatch
   on the Windows PE/COFF host. The firmware itself remains a RISC-V ELF. */
SECTIONS
{
    .vpp ALIGN(0x1000) :
    {
        __start_RV32_ISS_op_label_entries = .;
        KEEP(*(RV32_ISS_op_label_entries))
        __stop_RV32_ISS_op_label_entries = .;
        __start_RV32_ISS_op_global_fast_abort_and_fdd_labelPtr = .;
        KEEP(*(RV32_ISS_op_global_fast_abort_and_fdd_labelPtr))
    }
}
INSERT AFTER .data;
