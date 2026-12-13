#pragma once
/**
 * @file dma2_sg_tlm.hpp
 * @brief DMA2 (Data-Plane SG-DMA, DW_axi_dmac style) TLM-2.0 Model.
 *
 * Moves Ping/Pong payload between DTCM/LLRAM and HyperRAM,
 * optionally accumulating 16 x 24B per-client stats (R2-05), reports AXI errors
 * via status[2] (W1C), and asserts IRQ2 on completion.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <vector>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

struct Dma2Regs {
    uint32_t ctrl;       /* 0x00: [0]=START(W1P), [1]=IRQ_EN */
    uint32_t status;     /* 0x04: [0]=BUSY, [1]=DONE(W1C), [2]=AXI_ERR(W1C) */
    uint32_t src_addr;   /* 0x08: Source address (e.g. Ping/Pong in DLM) */
    uint32_t dst_addr;   /* 0x0C: Destination address (e.g. HyperRAM uni-netbuf) */
    uint32_t length;     /* 0x10: Total transfer bytes (e.g. 16384) */
    uint32_t client_idx; /* 0x14: Client index for hardware stats accumulator */
};

class Dma2SgTlm : public sc_core::sc_module {
public:
    static constexpr uint32_t STAT_BUSY    = 0x1U;
    static constexpr uint32_t STAT_DONE    = 0x2U;
    static constexpr uint32_t STAT_AXI_ERR = 0x4U;

    tlm_utils::simple_target_socket<Dma2SgTlm>    cfg_sock;
    tlm_utils::simple_initiator_socket<Dma2SgTlm> axi_sock;
    sc_core::sc_out<bool>                         irq_done; /* IRQ2 */

    SC_HAS_PROCESS(Dma2SgTlm);

    explicit Dma2SgTlm(sc_core::sc_module_name name, double burst_chunk_bytes = 256.0)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_done("irq_done"),
          burst_chunk_bytes_(static_cast<uint32_t>(burst_chunk_bytes)) {
        std::memset(&regs_, 0, sizeof(regs_));
        cfg_sock.register_b_transport(this, &Dma2SgTlm::cfg_b_transport);
        SC_THREAD(worker_thread);
        SC_METHOD(drive_irq);
        sensitive << irq_changed_;
    }

private:
    sc_core::sc_event irq_changed_;
    void drive_irq() {
        irq_done.write((regs_.status & STAT_DONE) && (regs_.ctrl & 0x2U));
    }

    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        uint32_t* ptr      = reinterpret_cast<uint32_t*>(trans.get_data_ptr());
        if (off >= sizeof(Dma2Regs) || (off & 3U) != 0U || trans.get_data_length() != 4U) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            // Poll samples DONE/ERR at the peripheral, after crossbar traversal.
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            std::memcpy(ptr, reinterpret_cast<const uint8_t*>(&regs_) + off, 4U);
        } else if (trans.is_write()) {
            const uint32_t val = *ptr;
            if (off == 0x00U) {
                regs_.ctrl = val & 0x2U;
                if (val & 0x1U) {
                    regs_.status |= STAT_BUSY;
                    start_ev_.notify(delay);
                }
            } else if (off == 0x04U) {
                regs_.status &= ~(val & (STAT_DONE | STAT_AXI_ERR));
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
            } else {
                std::memcpy(reinterpret_cast<uint8_t*>(&regs_) + off, &val, 4U);
            }
        }
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    void worker_thread() {
        std::vector<uint8_t> chunk(burst_chunk_bytes_);

        while (true) {
            wait(start_ev_);
            const uint32_t total_len = regs_.length;
            if (total_len == 0U) {
                regs_.status &= ~STAT_BUSY;
                continue;
            }

            const double t_start_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            uint32_t offset = 0;
            bool axi_err = false;

            /* Chunked AXI bursts allow DMA1 high-QoS preemption between chunks */
            while (offset < total_len) {
                const uint32_t cur = std::min(burst_chunk_bytes_, total_len - offset);

                tlm::tlm_generic_payload rd;
                rd.set_command(tlm::TLM_READ_COMMAND);
                rd.set_address(regs_.src_addr + offset);
                rd.set_data_ptr(chunk.data());
                rd.set_data_length(cur);
                rd.set_streaming_width(cur);
                sc_core::sc_time rd_d = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(rd, rd_d);
                if (rd.is_response_error()) {
                    axi_err = true;
                    break;
                }
                // Do not reserve the external bus before the DLM data is available.
                wait(rd_d);

                tlm::tlm_generic_payload wr;
                wr.set_command(tlm::TLM_WRITE_COMMAND);
                wr.set_address(regs_.dst_addr + offset);
                wr.set_data_ptr(chunk.data());
                wr.set_data_length(cur);
                wr.set_streaming_width(cur);
                sc_core::sc_time wr_d = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(wr, wr_d);
                if (wr.is_response_error()) {
                    axi_err = true;
                    break;
                }

                wait(wr_d);
                offset += cur;
            }

            const double t_end_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            std::ostringstream args;
            args << "{\"bytes\":" << total_len << ",\"client\":" << regs_.client_idx
                 << ",\"axi_err\":" << (axi_err ? 1 : 0) << "}";
            const auto size = total_len % 1024 == 0 ? std::to_string(total_len / 1024) + "KB"
                                                    : std::to_string(total_len) + "B";
            PerfettoTracer::instance().add_span(
                TraceLane::DMA2_SGDMA, axi_err ? "DMA2_AXI_ERR" : ("DMA2_SG_Move_" + size),
                "dma2", t_start_ns, t_end_ns - t_start_ns, args.str());

            regs_.status &= ~STAT_BUSY;
            regs_.status |= STAT_DONE;
            if (axi_err) {
                regs_.status |= STAT_AXI_ERR;
            }
            if (regs_.ctrl & 0x2U) {
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                PerfettoTracer::instance().add_instant(
                    TraceLane::DMA2_SGDMA, "IRQ2_DONE", "irq", t_end_ns);
            }
        }
    }

    Dma2Regs          regs_{};
    uint32_t          burst_chunk_bytes_;
    sc_core::sc_event start_ev_;
};

}  // namespace u380
