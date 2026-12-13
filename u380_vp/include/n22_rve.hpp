#pragma once
#include "core/common/instr.h"

// VP++ RVCOMMON.01. Compressed instructions are checked after expansion.
// Never interpret an immediate field as a register (notably CSR zimm).
inline bool invalid_rve_operand(Instruction& insn, const RV_ISA_Config& isa) {
    if (!(isa.cfg & csr_misa::E)) return false;
    const bool rd = insn.rd() >= 16;
    const bool rs1 = insn.rs1() >= 16;
    const bool rs2 = insn.rs2() >= 16;
    switch (insn.opcode()) {
    case 0x37: case 0x17: case 0x6f: return rd;                // LUI, AUIPC, JAL
    case 0x03: case 0x13: case 0x67: return rd || rs1;         // load, immediate, JALR
    case 0x23: case 0x63: return rs1 || rs2;                   // store, branch
    case 0x33: case 0x2f: return rd || rs1 || rs2;             // ALU, AMO
    case 0x73: return rd || (insn.funct3() < 4 && rs1);       // SYSTEM
    default: return false;
    }
}
