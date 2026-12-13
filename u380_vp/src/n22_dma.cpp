#include "core2_n22_stub.hpp"

#include <array>

namespace u380 {
namespace {

// Sign-extend into an RV32 register. All ALU and PC arithmetic wraps at 32 bits.
uint32_t extend(uint32_t value, unsigned bits) {
    const uint32_t sign = 1U << (bits - 1);
    return (value ^ sign) - sign;
}

} // namespace

// Execute the linked leaf driver from ILM. The behavioral replay supplies the
// calling convention and resumes at RET. Each instruction issues in one cycle,
// with blocking TLM data accesses charged separately by axi_transfer.
void Core2N22Stub::execute_dma(uint32_t base, uint32_t first, uint32_t second,
                               uint32_t length, uint32_t client) {
    std::array<uint32_t, 16> x{};
    // Only check true GPR operands. S/B immediates share the rd field,
    // and I immediates share the rs2 field.
    const auto reg = [&](unsigned index) -> uint32_t& {
        if (index >= x.size()) SC_REPORT_FATAL("N22", "Illegal RV32E register x16..x31");
        return x[index];
    };
    x[10] = base;
    x[11] = first;
    x[12] = second;
    x[13] = length;
    x[14] = client;
    x[15] = CELL_DTD_MMIO_BASE;
    const auto start = sc_core::sc_time_stamp();
    const sc_core::sc_time cycle(cyc_ns_, sc_core::SC_NS);
    uint32_t pc = 0;
    unsigned count = 0;
    unsigned polls = 0;
    while (true) {
        if ((pc & 3) || pc / 4 >= dma_program.size() || count >= 1000000)
            SC_REPORT_FATAL("N22", "Invalid DMA program PC or instruction limit reached");
        const uint32_t op = dma_program[pc / 4];
        const unsigned rd = (op >> 7) & 31;
        const unsigned funct3 = (op >> 12) & 7;
        const unsigned rs1 = (op >> 15) & 31;
        const unsigned rs2 = (op >> 20) & 31;
        const uint32_t imm = extend(op >> 20, 12);
        uint32_t next = pc + 4;
        wait(cycle);
        ++count;
        if (op == 0x00008067) break; // ret to the replay caller
        switch (op & 0x7f) {
        case 0x13:
            if (funct3 == 0) reg(rd) = reg(rs1) + imm;       // ADDI
            else if (funct3 == 7) reg(rd) = reg(rs1) & imm;  // ANDI
            else SC_REPORT_FATAL("N22", "Unsupported ALU instruction");
            break;
        case 0x03: { // LW
            const uint32_t addr = reg(rs1) + imm;
            if (funct3 != 2 || (addr & 3)) SC_REPORT_FATAL("N22", "Expected aligned LW");
            axi_read_bytes(addr, &reg(rd), sizeof(uint32_t));
            if (addr == base + 4) ++polls;
            break;
        }
        case 0x23: { // SW
            const uint32_t addr = reg(rs1) + extend(((op >> 25) << 5) | rd, 12);
            if (funct3 != 2 || (addr & 3)) SC_REPORT_FATAL("N22", "Expected aligned SW");
            mmio_write32(addr, reg(rs2));
            break;
        }
        case 0x63: { // BEQ
            if (funct3 != 0) SC_REPORT_FATAL("N22", "Unsupported branch");
            const uint32_t offset = ((op >> 31) << 12) | ((rd & 1) << 11) |
                                    (((op >> 25) & 63) << 5) | (rd & 30);
            if (reg(rs1) == reg(rs2)) next = pc + extend(offset, 13);
            break;
        }
        case 0x6f: { // JAL
            const uint32_t offset = ((op >> 31) << 20) | (op & 0xff000) |
                                    (((op >> 20) & 1) << 11) | ((op >> 20) & 0x7fe);
            reg(rd) = next;
            next = pc + extend(offset, 21);
            break;
        }
        default:
            SC_REPORT_FATAL("N22", "Unsupported instruction in RV32E DMA driver");
        }
        x[0] = 0;
        pc = next;
    }
    if (!(x[10] & 2) || (base == DMA1_NAT_MMIO_BASE && (x[10] & NAT_CH1_STAT_AXI_ERR)))
        SC_REPORT_FATAL("N22", "DMA driver returned unsuccessful status");
    active_->instructions += count;
    active_->polls += polls;
    active_->instruction_time += cycle * count;
    PerfettoTracer::instance().add_span(
        TraceLane::N22_CORE2, length ? "RV32_DMA2_DTD" : "RV32_DMA1", "n22_driver",
        start.to_seconds() * 1e9, (sc_core::sc_time_stamp() - start).to_seconds() * 1e9,
        "{\"packet\":" + std::to_string(replay->current) +
        ",\"instructions\":" + std::to_string(count) +
        ",\"polls\":" + std::to_string(polls) + "}");
}

} // namespace u380
