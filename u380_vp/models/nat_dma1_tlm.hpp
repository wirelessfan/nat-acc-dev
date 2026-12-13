#pragma once
/**
 * @file nat_dma1_tlm.hpp
 * @brief DMA1 (NATDMA) TLM-2.0 Model — 32B Fixed-Size NAT Hot-Table Prefetch Engine.
 *
 * Strictly implements nat_prefetch_dma_regs_t (0x00..0x20) from nat_dataplane_spec_v06_3.h:
 *   - Unpacks up to 8 x 14-bit entry_idx from idx_pack[0..3]
 *   - Issues pipelined 32B AXI4 RO bursts with configurable AXI Outstanding >= 4
 *   - Writes contiguous 32B entries to tcm_dst_base (DLM Slave or Local SRAM per Gate G7)
 *   - Pulses irq_done (IRQ1) and emits Perfetto trace spans
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <sstream>

#include "nat_dataplane_spec_v06_3.h"
#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

class NatDma1Tlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<NatDma1Tlm>    cfg_sock;  /* MMIO 0x00..0x24 */
    tlm_utils::simple_initiator_socket<NatDma1Tlm> axi_sock;  /* AXI4 Master (RO HyperRAM + WO DLM/SRAM) */
    sc_core::sc_out<bool>                          irq_done;  /* IRQ1 -> PLIC / N22 */

    SC_HAS_PROCESS(NatDma1Tlm);

    explicit NatDma1Tlm(sc_core::sc_module_name name,
                        uint32_t axi_outstanding = NAT_CH1_AXI_OUTSTANDING)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_done("irq_done"),
          axi_outstanding_(std::max(1U, axi_outstanding)) {
        std::memset(&regs_, 0, sizeof(regs_));
        cfg_sock.register_b_transport(this, &NatDma1Tlm::cfg_b_transport);
        SC_THREAD(worker_thread);
        SC_METHOD(drive_irq);
        sensitive << irq_changed_;
    }

private:
    // MMIO acknowledgements run in the initiator's process. Only this method
    // drives the SystemC signal, including during reset and W1C.
    sc_core::sc_event irq_changed_;
    void drive_irq() {
        irq_done.write((regs_.status & NAT_CH1_STAT_DONE) && (regs_.ctrl & NAT_CH1_CTRL_IRQ_EN));
    }

    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        uint32_t* ptr      = reinterpret_cast<uint32_t*>(trans.get_data_ptr());

        if (off >= sizeof(nat_prefetch_dma_regs_t) || (off & 3U) != 0U || trans.get_data_length() != 4U) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            uint32_t val = 0;
            std::memcpy(&val, reinterpret_cast<const uint8_t*>(&regs_) + off, 4U);
            *ptr = val;
        } else if (trans.is_write()) {
            const uint32_t val = *ptr;
            if (off == offsetof(nat_prefetch_dma_regs_t, ctrl)) {
                if (val & NAT_CH1_CTRL_SOFT_RST) {
                    std::memset(&regs_, 0, sizeof(regs_));
                    irq_changed_.notify(sc_core::SC_ZERO_TIME);
                } else {
                    regs_.ctrl = val & NAT_CH1_CTRL_IRQ_EN;
                    if (val & NAT_CH1_CTRL_START) {
                        regs_.status |= NAT_CH1_STAT_BUSY;
                        start_ev_.notify(delay);
                    }
                }
            } else if (off == offsetof(nat_prefetch_dma_regs_t, status)) {
                /* W1C for DONE and AXI_ERR */
                regs_.status &= ~(val & (NAT_CH1_STAT_DONE | NAT_CH1_STAT_AXI_ERR));
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
            } else {
                std::memcpy(reinterpret_cast<uint8_t*>(&regs_) + off, &val, 4U);
            }
        }

        delay += sc_core::sc_time(5.0, sc_core::SC_NS); /* 1 cyc MMIO access */
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    void worker_thread() {
        while (true) {
            wait(start_ev_);

            const uint32_t count = std::min<uint32_t>(regs_.batch_count & 0xFU, NAT_CH1_BATCH_MAX);
            if (count == 0U) {
                regs_.status &= ~NAT_CH1_STAT_BUSY;
                continue;
            }

            const double t_start_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            bool axi_err            = false;
            sc_core::sc_time total_batch_time = sc_core::SC_ZERO_TIME;

            /* Model pipelined AXI Outstanding reads in waves of axi_outstanding_ */
            uint32_t issued = 0;
            while (issued < count) {
                const uint32_t wave = std::min(axi_outstanding_, count - issued);
                sc_core::sc_time wave_max_delay = sc_core::SC_ZERO_TIME;

                for (uint32_t w = 0; w < wave; ++w) {
                    const uint32_t i     = issued + w;
                    const uint32_t pack  = regs_.idx_pack[i >> 1];
                    const uint32_t idx   = ((i & 1U) == 0U) ? (pack & NAT_CH1_IDX_MASK) : ((pack >> 16) & NAT_CH1_IDX_MASK);
                    const uint32_t src_a = regs_.hot_table_base + (idx << 5); /* idx * 32B */
                    const uint32_t dst_a = regs_.tcm_dst_base + (i << 5);

                    uint8_t entry_buf[sizeof(nat_hot_entry_t)];
                    tlm::tlm_generic_payload rd;
                    rd.set_command(tlm::TLM_READ_COMMAND);
                    rd.set_address(src_a);
                    rd.set_data_ptr(entry_buf);
                    rd.set_data_length(sizeof(entry_buf));
                    rd.set_streaming_width(sizeof(entry_buf));

                    sc_core::sc_time rd_delay = sc_core::SC_ZERO_TIME;
                    axi_sock->b_transport(rd, rd_delay);
                    if (rd.is_response_error()) {
                        axi_err = true;
                        break;
                    }
                    // Replay issues one entry. Keep its DLM write behind the read
                    // completion while retaining annotated parallel batch waves.
                    if (wave == 1) {
                        wait(rd_delay);
                        rd_delay = sc_core::SC_ZERO_TIME;
                    }

                    /* Write 32B entry contiguously into N22 DLM / Local SRAM */
                    tlm::tlm_generic_payload wr;
                    wr.set_command(tlm::TLM_WRITE_COMMAND);
                    wr.set_address(dst_a);
                    wr.set_data_ptr(entry_buf);
                    wr.set_data_length(sizeof(entry_buf));
                    wr.set_streaming_width(sizeof(entry_buf));

                    sc_core::sc_time wr_delay = sc_core::SC_ZERO_TIME;
                    axi_sock->b_transport(wr, wr_delay);
                    if (wr.is_response_error()) {
                        axi_err = true;
                        break;
                    }

                    /* Pipelined wave overlaps base latency L across wave transactions */
                    const sc_core::sc_time one_t = rd_delay + wr_delay;
                    if (one_t > wave_max_delay) {
                        wave_max_delay = one_t;
                    }
                }

                /* Small burst stagger per outstanding slot (20 ns = 4 cyc @ 200 MHz) */
                const sc_core::sc_time wave_time =
                    wave_max_delay + sc_core::sc_time(20.0 * (wave > 0 ? (wave - 1) : 0), sc_core::SC_NS);
                wait(wave_time);
                total_batch_time += wave_time;
                issued += wave;
                if (axi_err) break;
            }

            const double t_end_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            std::ostringstream args;
            args << "{\"count\":" << count << ",\"dst\":\"0x" << std::hex << regs_.tcm_dst_base << "\"}";
            PerfettoTracer::instance().add_span(
                TraceLane::DMA1_NAT, "DMA1_Prefetch_32Bx" + std::to_string(count),
                "dma1", t_start_ns, t_end_ns - t_start_ns, args.str());

            regs_.status &= ~NAT_CH1_STAT_BUSY;
            regs_.status |= NAT_CH1_STAT_DONE;
            if (axi_err) {
                regs_.status |= NAT_CH1_STAT_AXI_ERR;
            }
            if (regs_.ctrl & NAT_CH1_CTRL_IRQ_EN) {
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                PerfettoTracer::instance().add_instant(
                    TraceLane::DMA1_NAT, "IRQ1_DONE", "irq", t_end_ns);
            }
        }
    }

    nat_prefetch_dma_regs_t regs_{};
    uint32_t                axi_outstanding_;
    sc_core::sc_event       start_ev_;
};

}  // namespace u380
