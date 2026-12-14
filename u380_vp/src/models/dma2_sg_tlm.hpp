#pragma once
/**
 * @file dma2_sg_tlm.hpp
 * @brief DMA2 (Data-Plane SG-DMA, DW_axi_dmac style) TLM-2.0 Model.
 *
 * V0.9.5.3: Supports three backward-compatible execution modes:
 *   1. Legacy Sync Single-Transfer (ctrl[0]=START)
 *   2. Async Pipelined Queue (ctrl[0]=START | ctrl[3]=ASYNC_EN, FIFO depth 32)
 *   3. Hardware Scatter-Gather Chain (ctrl[2]=SG_START [| ctrl[3]=ASYNC_EN], up to 64 descs/kick)
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <sstream>
#include <vector>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

struct Dma2SgDesc {
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t length;
    uint32_t client_idx;
};

struct Dma2Regs {
    uint32_t ctrl;          /* 0x00: [0]=START(W1P), [1]=IRQ_EN, [2]=SG_START(W1P), [3]=ASYNC_EN */
    uint32_t status;        /* 0x04: [0]=BUSY, [1]=DONE(W1C), [2]=AXI_ERR(W1C) */
    uint32_t src_addr;      /* 0x08: Source address */
    uint32_t dst_addr;      /* 0x0C: Destination address */
    uint32_t length;        /* 0x10: Total transfer bytes */
    uint32_t client_idx;    /* 0x14: Client index for hardware stats accumulator */
    uint32_t sg_desc_addr;  /* 0x18: Base address of Dma2SgDesc array */
    uint32_t sg_desc_count; /* 0x1C: Number of descriptors in SG chain (1..64) */
    uint32_t queue_depth;   /* 0x20: (RO) Current pending/in-flight jobs in HW FIFO */
    uint32_t completed_cnt; /* 0x24: (RO) Monotonic completed DMA2 jobs */
    uint32_t sg_descs_done; /* 0x28: (RO) Monotonic completed SG descriptors */
    uint32_t err_tag_mask;  /* 0x2C: (RO/W1C) Per-tag AXI error bitmask (bit = client_idx & 31, bit31 = FIFO_OVF) */
    uint32_t fifo_ovf_cnt;  /* 0x30: (RO) Rejected submissions when queue_depth >= MAX_QUEUE (32) */
};

class Dma2SgTlm : public sc_core::sc_module {
public:
    static constexpr uint32_t CTRL_START    = 0x1U;
    static constexpr uint32_t CTRL_IRQ_EN   = 0x2U;
    static constexpr uint32_t CTRL_SG_START = 0x4U;
    static constexpr uint32_t CTRL_ASYNC    = 0x8U;

    static constexpr uint32_t STAT_BUSY     = 0x1U;
    static constexpr uint32_t STAT_DONE     = 0x2U;
    static constexpr uint32_t STAT_AXI_ERR  = 0x4U;
    static constexpr uint32_t STAT_FIFO_OVF = 0x8U;
    static constexpr size_t   MAX_QUEUE     = 32U;
    static constexpr uint32_t MAX_SG_DESCS  = 64U;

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
    struct Dma2Job {
        bool     is_sg = false;
        uint32_t src_addr = 0;
        uint32_t dst_addr = 0;
        uint32_t length = 0;
        uint32_t client_idx = 0;
        uint32_t sg_desc_addr = 0;
        uint32_t sg_desc_count = 0;
    };

    sc_core::sc_event irq_changed_;
    void drive_irq() {
        irq_done.write((regs_.status & STAT_DONE) && (regs_.ctrl & CTRL_IRQ_EN));
    }

    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        uint32_t* ptr      = reinterpret_cast<uint32_t*>(trans.get_data_ptr());
        if (off >= sizeof(Dma2Regs) || (off & 3U) != 0U || trans.get_data_length() != 4U) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            std::memcpy(ptr, reinterpret_cast<const uint8_t*>(&regs_) + off, 4U);
        } else if (trans.is_write()) {
            const uint32_t val = *ptr;
            if (off == 0x00U) {
                regs_.ctrl = val & (CTRL_IRQ_EN | CTRL_ASYNC);
                const bool kick_single = (val & CTRL_START) != 0U;
                const bool kick_sg     = (val & CTRL_SG_START) != 0U;
                if (kick_single || kick_sg) {
                    const size_t cur_depth = job_queue_.size() + (in_flight_ ? 1U : 0U);
                    if (cur_depth >= MAX_QUEUE) {
                        regs_.status |= (STAT_AXI_ERR | STAT_FIFO_OVF);
                        regs_.err_tag_mask |= (1U << 31);
                        ++regs_.fifo_ovf_cnt;
                        irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    } else {
                        Dma2Job job;
                        job.is_sg         = kick_sg;
                        job.src_addr      = regs_.src_addr;
                        job.dst_addr      = regs_.dst_addr;
                        job.length        = regs_.length;
                        job.client_idx    = regs_.client_idx;
                        job.sg_desc_addr  = regs_.sg_desc_addr;
                        job.sg_desc_count = std::min<uint32_t>(regs_.sg_desc_count, MAX_SG_DESCS);
                        job_queue_.push_back(job);
                        regs_.queue_depth = uint32_t(job_queue_.size()) + (in_flight_ ? 1U : 0U);
                        regs_.status |= STAT_BUSY;
                        start_ev_.notify(delay);
                    }
                }
            } else if (off == 0x04U) {
                regs_.status &= ~(val & (STAT_DONE | STAT_AXI_ERR | STAT_FIFO_OVF));
                if (val & STAT_AXI_ERR) regs_.err_tag_mask = 0U;
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
            } else if (off == 0x2CU) {
                regs_.err_tag_mask &= ~val;
                if (regs_.err_tag_mask == 0U) {
                    regs_.status &= ~(STAT_AXI_ERR | STAT_FIFO_OVF);
                }
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
            } else if (off < 0x20U) {
                std::memcpy(reinterpret_cast<uint8_t*>(&regs_) + off, &val, 4U);
            }
        }
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    bool execute_transfer(uint32_t src_addr, uint32_t dst_addr, uint32_t total_len,
                          std::vector<uint8_t>& chunk) {
        uint32_t offset = 0;
        while (offset < total_len) {
            const uint32_t cur = std::min(burst_chunk_bytes_, total_len - offset);

            tlm::tlm_generic_payload rd;
            rd.set_command(tlm::TLM_READ_COMMAND);
            rd.set_address(src_addr + offset);
            rd.set_data_ptr(chunk.data());
            rd.set_data_length(cur);
            rd.set_streaming_width(cur);
            sc_core::sc_time rd_d = sc_core::SC_ZERO_TIME;
            axi_sock->b_transport(rd, rd_d);
            if (rd.is_response_error()) return false;
            wait(rd_d);

            tlm::tlm_generic_payload wr;
            wr.set_command(tlm::TLM_WRITE_COMMAND);
            wr.set_address(dst_addr + offset);
            wr.set_data_ptr(chunk.data());
            wr.set_data_length(cur);
            wr.set_streaming_width(cur);
            sc_core::sc_time wr_d = sc_core::SC_ZERO_TIME;
            axi_sock->b_transport(wr, wr_d);
            if (wr.is_response_error()) return false;
            wait(wr_d);

            offset += cur;
        }
        return true;
    }

    void worker_thread() {
        std::vector<uint8_t> chunk(burst_chunk_bytes_);
        std::vector<Dma2SgDesc> sg_buf(MAX_SG_DESCS);

        while (true) {
            if (job_queue_.empty()) {
                wait(start_ev_);
                continue;
            }
            Dma2Job job = job_queue_.front();
            job_queue_.pop_front();
            in_flight_ = true;
            regs_.queue_depth = uint32_t(job_queue_.size()) + 1U;

            const double t_start_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            bool axi_err = false;
            uint32_t job_err_mask = 0U;
            uint32_t total_bytes = 0U;
            uint32_t descs_ran = 0U;

            if (!job.is_sg) {
                if (job.length > 0U) {
                    total_bytes = job.length;
                    if (!execute_transfer(job.src_addr, job.dst_addr, job.length, chunk)) {
                        axi_err = true;
                        job_err_mask |= (1U << (job.client_idx & 31U));
                    }
                    descs_ran = 1U;
                }
            } else if (job.sg_desc_count > 0U) {
                const uint32_t desc_bytes = job.sg_desc_count * uint32_t(sizeof(Dma2SgDesc));
                tlm::tlm_generic_payload rd_desc;
                rd_desc.set_command(tlm::TLM_READ_COMMAND);
                rd_desc.set_address(job.sg_desc_addr);
                rd_desc.set_data_ptr(reinterpret_cast<uint8_t*>(sg_buf.data()));
                rd_desc.set_data_length(desc_bytes);
                rd_desc.set_streaming_width(desc_bytes);
                sc_core::sc_time dd = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(rd_desc, dd);
                if (rd_desc.is_response_error()) {
                    axi_err = true;
                    job_err_mask |= (1U << (job.client_idx & 31U));
                } else {
                    wait(dd);
                    for (uint32_t i = 0; i < job.sg_desc_count; ++i) {
                        const auto& d = sg_buf[i];
                        if (d.length == 0U) continue;
                        total_bytes += d.length;
                        if (!execute_transfer(d.src_addr, d.dst_addr, d.length, chunk)) {
                            axi_err = true;
                            job_err_mask |= (1U << (d.client_idx & 31U));
                            continue;
                        }
                        ++descs_ran;
                        ++regs_.sg_descs_done;
                    }
                }
            }

            const double t_end_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            if (total_bytes > 0U || axi_err) {
                std::ostringstream args;
                args << "{\"bytes\":" << total_bytes << ",\"client\":" << job.client_idx
                     << ",\"sg\":" << (job.is_sg ? 1 : 0) << ",\"descs\":" << descs_ran
                     << ",\"axi_err\":" << (axi_err ? 1 : 0) << "}";
                const auto size = total_bytes % 1024 == 0 ? std::to_string(total_bytes / 1024) + "KB"
                                                          : std::to_string(total_bytes) + "B";
                const std::string name = axi_err ? "DMA2_AXI_ERR"
                                                 : (job.is_sg ? ("DMA2_HW_SG_" + size) : ("DMA2_SG_Move_" + size));
                PerfettoTracer::instance().add_span(
                    TraceLane::DMA2_SGDMA, name, "dma2",
                    t_start_ns, t_end_ns - t_start_ns, args.str());
            }

            in_flight_ = false;
            ++regs_.completed_cnt;
            regs_.queue_depth = uint32_t(job_queue_.size());
            if (axi_err) {
                regs_.status |= STAT_AXI_ERR;
                regs_.err_tag_mask |= job_err_mask;
            }
            if (job_queue_.empty()) {
                regs_.status &= ~STAT_BUSY;
                regs_.status |= STAT_DONE;
                if (regs_.ctrl & CTRL_IRQ_EN) {
                    irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    PerfettoTracer::instance().add_instant(
                        TraceLane::DMA2_SGDMA, "IRQ2_DONE", "irq", t_end_ns);
                }
            }
        }
    }

    Dma2Regs            regs_{};
    uint32_t            burst_chunk_bytes_;
    bool                in_flight_ = false;
    std::deque<Dma2Job> job_queue_;
    sc_core::sc_event   start_ev_;
};

}  // namespace u380
