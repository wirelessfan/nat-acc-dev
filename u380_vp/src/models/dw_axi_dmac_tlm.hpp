#pragma once
/**
 * @file dw_axi_dmac_tlm.hpp
 * @brief V0.9.8 Step 4: Native Synopsys DW AXI DMAC (4-Channel) SystemC/TLM-2.0 Model.
 *
 * Implements native DW AXI DMAC register semantics, 64-byte LLI fetching,
 * CHEN/CHABORT write-enable handshakes, per-channel error isolation,
 * OSR_LMT readback, and concurrent 4-channel execution on the shared AXI bus.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "perfetto_tracer.hpp"
#include "u380_dw_axi_dmac_ssot.h"
#include "u380_mem_map.hpp"

namespace u380 {

struct DwChanMetrics {
    uint32_t xfers_done  = 0U;
    uint32_t lli_fetched = 0U;
    uint32_t err_cnt     = 0U;
    uint32_t abort_cnt   = 0U;
    uint64_t bytes_moved = 0U;
    double   last_done_ns = 0.0;
};

class DwAxiDmacTlm : public sc_core::sc_module {
public:
    static constexpr uint32_t NUM_CHANS = U380_DW_DMAC_DEFAULT_CHANS; /* 4 */

    tlm_utils::simple_target_socket<DwAxiDmacTlm>    cfg_sock;
    tlm_utils::simple_initiator_socket<DwAxiDmacTlm> axi_sock;
    sc_core::sc_out<bool>                            irq_done;

    SC_HAS_PROCESS(DwAxiDmacTlm);

    explicit DwAxiDmacTlm(sc_core::sc_module_name name,
                          uint32_t burst_chunk_bytes = 256U,
                          bool hw_hs_16_if = true)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_done("irq_done"),
          burst_chunk_bytes_(std::max<uint32_t>(64U, burst_chunk_bytes)),
          hw_hs_16_if_(hw_hs_16_if) {
        reset_state();
        cfg_sock.register_b_transport(this, &DwAxiDmacTlm::cfg_b_transport);

        SC_METHOD(drive_irq);
        sensitive << irq_changed_;

        SC_THREAD(chan0_worker);
        SC_THREAD(chan1_worker);
        SC_THREAD(chan2_worker);
        SC_THREAD(chan3_worker);
    }

    const std::array<DwChanMetrics, NUM_CHANS>& chan_metrics() const { return metrics_; }
    uint32_t total_irq_asserts() const { return irq_asserts_; }

private:
    struct ChanRegs {
        uint32_t sar_l = 0U, sar_h = 0U;
        uint32_t dar_l = 0U, dar_h = 0U;
        uint32_t block_ts = 0U;
        uint32_t ctl_l = 0U, ctl_h = 0U;
        uint32_t cfg_l = 0U, cfg_h = 0U;
        uint32_t llp_l = 0U, llp_h = 0U;
        uint32_t status_l = 0U, status_h = 0U;
        uint32_t intstatus_ena = 0U;
        uint32_t intstatus = 0U;
        uint32_t intsignal_ena = 0U;
    };

    void reset_state() {
        dmac_cfg_ = 0U;
        dmac_chen_ = 0U;
        dmac_chsusp_ = 0U;
        dmac_chabort_ = 0U;
        for (uint32_t i = 0U; i < NUM_CHANS; ++i) {
            ch_[i] = ChanRegs{};
        }
    }

    bool chan_irq_active(uint32_t c) const {
        return (ch_[c].intstatus & ch_[c].intstatus_ena & ch_[c].intsignal_ena) != 0U;
    }

    uint32_t compute_dmac_intstatus() const {
        uint32_t v = 0U;
        for (uint32_t c = 0U; c < NUM_CHANS; ++c) {
            if (ch_[c].intstatus & ch_[c].intstatus_ena) {
                v |= (1U << c);
            }
        }
        return v;
    }

    void drive_irq() {
        bool lvl = false;
        if (dmac_cfg_ & U380_DW_CFG_INT_EN) {
            for (uint32_t c = 0U; c < NUM_CHANS; ++c) {
                if (chan_irq_active(c)) {
                    lvl = true;
                    break;
                }
            }
        }
        if (lvl && !prev_irq_lvl_) {
            ++irq_asserts_;
        }
        prev_irq_lvl_ = lvl;
        irq_done.write(lvl);
    }

    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        if ((off & 3U) != 0U || trans.get_data_length() != 4U ||
            off >= (U380_DW_DMAC_COMMON_LEN + NUM_CHANS * U380_DW_DMAC_CHAN_STRIDE)) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }
        uint32_t* ptr = reinterpret_cast<uint32_t*>(trans.get_data_ptr());

        if (trans.is_read()) {
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            *ptr = read_reg(off);
        } else if (trans.is_write()) {
            const uint32_t val = *ptr;
            write_reg(off, val, delay);
        }

        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    uint32_t read_reg(uint32_t off) const {
        if (off < U380_DW_DMAC_COMMON_LEN) {
            switch (off) {
                case U380_DW_REG_ID:          return U380_DW_DMAC_ID_VAL;
                case U380_DW_REG_COMPVER:     return U380_DW_DMAC_COMPVER_VAL;
                case U380_DW_REG_CFG:         return dmac_cfg_;
                case U380_DW_REG_CHEN_L:      return dmac_chen_;
                case U380_DW_REG_CHSUSP_L:    return dmac_chsusp_;
                case U380_DW_REG_CHABORT_L:   return dmac_chabort_;
                case U380_DW_REG_INTSTATUS:   return compute_dmac_intstatus();
                case U380_DW_REG_RESET:       return reset_pending_ ? 1U : 0U;
                default:                      return 0U;
            }
        }
        const uint32_t ch = (off - U380_DW_DMAC_COMMON_LEN) / U380_DW_DMAC_CHAN_STRIDE;
        const uint32_t r  = (off - U380_DW_DMAC_COMMON_LEN) % U380_DW_DMAC_CHAN_STRIDE;
        if (ch >= NUM_CHANS) return 0U;
        const auto& c = ch_[ch];
        switch (r) {
            case U380_DW_CH_SAR_L:         return c.sar_l;
            case U380_DW_CH_SAR_H:         return c.sar_h;
            case U380_DW_CH_DAR_L:         return c.dar_l;
            case U380_DW_CH_DAR_H:         return c.dar_h;
            case U380_DW_CH_BLOCK_TS:      return c.block_ts;
            case U380_DW_CH_CTL_L:         return c.ctl_l;
            case U380_DW_CH_CTL_H:         return c.ctl_h;
            case U380_DW_CH_CFG_L:         return c.cfg_l;
            case U380_DW_CH_CFG_H:         return c.cfg_h;
            case U380_DW_CH_LLP_L:         return c.llp_l;
            case U380_DW_CH_LLP_H:         return c.llp_h;
            case U380_DW_CH_STATUS_L:      return c.status_l;
            case U380_DW_CH_STATUS_H:      return c.status_h;
            case U380_DW_CH_INTSTATUS_ENA: return c.intstatus_ena;
            case U380_DW_CH_INTSTATUS:     return c.intstatus & c.intstatus_ena;
            case U380_DW_CH_INTSIGNAL_ENA: return c.intsignal_ena;
            default:                       return 0U;
        }
    }

    void write_reg(uint32_t off, uint32_t val, const sc_core::sc_time& delay) {
        if (off < U380_DW_DMAC_COMMON_LEN) {
            switch (off) {
                case U380_DW_REG_CFG:
                    dmac_cfg_ = val & (U380_DW_CFG_DMAC_EN | U380_DW_CFG_INT_EN);
                    irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    break;
                case U380_DW_REG_CHEN_L: {
                    if (reset_pending_) break;
                    /* Write-enable bits live at [15:8] for <=8-channel map */
                    const uint32_t we_mask = (val >> U380_DW_CHEN_WE_SHIFT_8CH) & ((1U << NUM_CHANS) - 1U);
                    for (uint32_t i = 0U; i < NUM_CHANS; ++i) {
                        if (!(we_mask & (1U << i))) continue;
                        const bool en = (val & (1U << i)) != 0U;
                        if (en) {
                            if ((dmac_cfg_ & U380_DW_CFG_DMAC_EN) && !(dmac_chen_ & (1U << i)) && !ch_active_[i]) {
                                ch_disable_req_[i] = false;
                                ch_abort_req_[i]   = false;
                                dmac_chen_ |= (1U << i);
                                ch_start_ev_[i].notify(delay);
                            }
                        } else {
                            /* Request channel disable: keep CHEN=1 until physical bus quiesce! */
                            if (ch_active_[i]) {
                                ch_disable_req_[i] = true;
                            } else {
                                ch_start_ev_[i].cancel();
                                ch_disable_req_[i] = false;
                                dmac_chen_ &= ~(1U << i);
                            }
                        }
                    }
                    break;
                }
                case U380_DW_REG_CHSUSP_L: {
                    const uint32_t we_mask = (val >> U380_DW_CHEN_WE_SHIFT_8CH) & ((1U << NUM_CHANS) - 1U);
                    dmac_chsusp_ = (dmac_chsusp_ & ~we_mask) | (val & we_mask);
                    break;
                }
                case U380_DW_REG_CHABORT_L: {
                    const uint32_t we_mask = (val >> U380_DW_CHEN_WE_SHIFT_8CH) & ((1U << NUM_CHANS) - 1U);
                    for (uint32_t i = 0U; i < NUM_CHANS; ++i) {
                        if (!(we_mask & (1U << i))) continue;
                        if (val & (1U << i)) {
                            if (ch_active_[i] || (dmac_chen_ & (1U << i))) {
                                dmac_chabort_ |= (1U << i);
                                ch_abort_req_[i] = true;
                            } else {
                                /* Already idle: abort completes immediately */
                                dmac_chabort_ &= ~(1U << i);
                                ch_[i].intstatus |= U380_DW_IRQ_CH_ABORTED;
                                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                            }
                        }
                    }
                    break;
                }
                case U380_DW_REG_RESET:
                    if (val & 1U) {
                        ++reset_gen_;
                        bool any_active = false;
                        for (uint32_t i = 0U; i < NUM_CHANS; ++i) {
                            ch_start_ev_[i].cancel();
                            if (ch_active_[i]) {
                                any_active = true;
                                ch_disable_req_[i] = true;
                            } else {
                                dmac_chen_ &= ~(1U << i);
                            }
                        }
                        if (any_active) {
                            /* Keep RESET=1 and active CHEN bits asserted until physical quiesce */
                            reset_pending_ = true;
                        } else {
                            reset_pending_ = false;
                            reset_state();
                        }
                        irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    }
                    break;
                default:
                    break;
            }
            return;
        }

        const uint32_t ch = (off - U380_DW_DMAC_COMMON_LEN) / U380_DW_DMAC_CHAN_STRIDE;
        const uint32_t r  = (off - U380_DW_DMAC_COMMON_LEN) % U380_DW_DMAC_CHAN_STRIDE;
        if (ch >= NUM_CHANS) return;
        auto& c = ch_[ch];
        switch (r) {
            case U380_DW_CH_SAR_L:         c.sar_l = val; break;
            case U380_DW_CH_SAR_H:         c.sar_h = val; break;
            case U380_DW_CH_DAR_L:         c.dar_l = val; break;
            case U380_DW_CH_DAR_H:         c.dar_h = val; break;
            case U380_DW_CH_BLOCK_TS:      c.block_ts = val & 0x3FFFFFU; break;
            case U380_DW_CH_CTL_L:         c.ctl_l = val; break;
            case U380_DW_CH_CTL_H:         c.ctl_h = val; break;
            case U380_DW_CH_CFG_L:         c.cfg_l = val; break;
            case U380_DW_CH_CFG_H:         c.cfg_h = val; break;
            case U380_DW_CH_LLP_L:         c.llp_l = val; break;
            case U380_DW_CH_LLP_H:         c.llp_h = val; break;
            case U380_DW_CH_INTSTATUS_ENA:
                c.intstatus_ena = val;
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_DW_CH_INTSIGNAL_ENA:
                c.intsignal_ena = val;
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_DW_CH_INTCLEAR:
                c.intstatus &= ~val;
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            default:
                break;
        }
    }

    bool chan_stop_requested(uint32_t ch, uint32_t start_reset_gen) const {
        return ch_abort_req_[ch] || ch_disable_req_[ch] || reset_pending_ || (reset_gen_ != start_reset_gen);
    }

    /* Execute a single block transfer; returns 0 on OK, or DW IRQ error bit / CH_ABORTED */
    uint32_t run_block(uint32_t ch, uint32_t start_reset_gen, uint32_t sar, uint32_t dar, uint32_t block_ts,
                       uint32_t ctl_l, std::vector<uint8_t>& buf, uint64_t& bytes_out) {
        const uint32_t src_w_enc = (ctl_l >> U380_DW_CTL_L_SRC_WIDTH_POS) & 0x7U;
        const bool src_noinc = (((ctl_l >> U380_DW_CTL_L_SRC_INC_POS) & 0x1U) == U380_DW_INC_NOCHANGE);
        const bool dst_noinc = (((ctl_l >> U380_DW_CTL_L_DST_INC_POS) & 0x1U) == U380_DW_INC_NOCHANGE);

        const uint32_t total_len = (block_ts + 1U) << src_w_enc;
        uint32_t off = 0U;

        while (off < total_len) {
            if (chan_stop_requested(ch, start_reset_gen)) {
                return U380_DW_IRQ_CH_ABORTED;
            }
            const uint32_t cur = std::min(burst_chunk_bytes_, total_len - off);
            const uint32_t s_addr = src_noinc ? sar : (sar + off);
            const uint32_t d_addr = dst_noinc ? dar : (dar + off);

            tlm::tlm_generic_payload rd;
            rd.set_command(tlm::TLM_READ_COMMAND);
            rd.set_address(s_addr);
            rd.set_data_ptr(buf.data());
            rd.set_data_length(cur);
            rd.set_streaming_width(cur);
            sc_core::sc_time rd_d = sc_core::SC_ZERO_TIME;
            axi_sock->b_transport(rd, rd_d);
            if (rd.is_response_error()) {
                return U380_DW_IRQ_SRC_DEC_ERR;
            }
            wait(rd_d);

            if (chan_stop_requested(ch, start_reset_gen)) {
                return U380_DW_IRQ_CH_ABORTED;
            }

            tlm::tlm_generic_payload wr;
            wr.set_command(tlm::TLM_WRITE_COMMAND);
            wr.set_address(d_addr);
            wr.set_data_ptr(buf.data());
            wr.set_data_length(cur);
            wr.set_streaming_width(cur);
            sc_core::sc_time wr_d = sc_core::SC_ZERO_TIME;
            axi_sock->b_transport(wr, wr_d);
            if (wr.is_response_error()) {
                return U380_DW_IRQ_DST_DEC_ERR;
            }
            wait(wr_d);

            if (reset_pending_ || reset_gen_ != start_reset_gen) {
                return U380_DW_IRQ_CH_ABORTED;
            }

            off += cur;
            bytes_out += cur;
            ch_[ch].sar_l = src_noinc ? sar : (sar + off);
            ch_[ch].dar_l = dst_noinc ? dar : (dar + off);
        }
        return 0U;
    }

    void chan_worker(uint32_t ch) {
        std::vector<uint8_t> buf(burst_chunk_bytes_);
        while (true) {
            wait(ch_start_ev_[ch]);
            if (reset_pending_ || !(dmac_chen_ & (1U << ch))) continue;

            const uint32_t start_reset_gen = reset_gen_;
            ch_active_[ch] = true;
            const double t_start_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            uint64_t xfer_bytes = 0U;
            uint32_t llis_ran = 0U;
            uint32_t err_bit = 0U;

            const uint32_t src_mblk = (ch_[ch].cfg_l >> U380_DW_CFG_L_SRC_MBLK_POS) & 0x3U;
            const uint32_t dst_mblk = (ch_[ch].cfg_l >> U380_DW_CFG_L_DST_MBLK_POS) & 0x3U;
            const bool is_lli = (src_mblk == U380_DW_MBLK_LLI) || (dst_mblk == U380_DW_MBLK_LLI);

            if (!is_lli) {
                err_bit = run_block(ch, start_reset_gen, ch_[ch].sar_l, ch_[ch].dar_l,
                                    ch_[ch].block_ts, ch_[ch].ctl_l, buf, xfer_bytes);
                if (err_bit == 0U && !chan_stop_requested(ch, start_reset_gen)) {
                    ch_[ch].intstatus |= (U380_DW_IRQ_BLOCK_TRF | U380_DW_IRQ_DMA_TRF);
                }
            } else {
                uint32_t cur_llp = ch_[ch].llp_l;
                constexpr uint32_t MAX_LLI_STEPS = 256U;
                bool lli_done = false;
                for (uint32_t step = 0U; step < MAX_LLI_STEPS; ++step) {
                    if (chan_stop_requested(ch, start_reset_gen)) {
                        err_bit = U380_DW_IRQ_CH_ABORTED;
                        break;
                    }
                    if ((cur_llp & (U380_DW_DMAC_LLI_ALIGN - 1U)) != 0U || cur_llp == 0U) {
                        err_bit = U380_DW_IRQ_LLI_RD_DEC_ERR;
                        break;
                    }

                    u380_dw_lli_t lli{};
                    tlm::tlm_generic_payload rd_lli;
                    rd_lli.set_command(tlm::TLM_READ_COMMAND);
                    rd_lli.set_address(cur_llp);
                    rd_lli.set_data_ptr(reinterpret_cast<uint8_t*>(&lli));
                    rd_lli.set_data_length(sizeof(u380_dw_lli_t));
                    rd_lli.set_streaming_width(sizeof(u380_dw_lli_t));
                    sc_core::sc_time ld = sc_core::SC_ZERO_TIME;
                    axi_sock->b_transport(rd_lli, ld);
                    if (rd_lli.is_response_error()) {
                        err_bit = U380_DW_IRQ_LLI_RD_DEC_ERR;
                        break;
                    }
                    wait(ld);
                    if (chan_stop_requested(ch, start_reset_gen)) {
                        err_bit = U380_DW_IRQ_CH_ABORTED;
                        break;
                    }
                    ++llis_ran;
                    ++metrics_[ch].lli_fetched;

                    if ((lli.ctl_h & U380_DW_CTL_H_LLI_VALID) == 0U) {
                        /* Synopsys DW spec: invalid LLI raises SHADOWREG_OR_LLI_INVALID_ERR (never DMA_TRF!) */
                        err_bit = U380_DW_IRQ_LLI_INVALID_ERR;
                        break;
                    }

                    ch_[ch].sar_l    = lli.sar_l;
                    ch_[ch].dar_l    = lli.dar_l;
                    ch_[ch].block_ts = lli.block_ts;
                    ch_[ch].ctl_l    = lli.ctl_l;
                    ch_[ch].ctl_h    = lli.ctl_h;
                    ch_[ch].llp_l    = lli.llp_l;

                    err_bit = run_block(ch, start_reset_gen, lli.sar_l, lli.dar_l,
                                        lli.block_ts, lli.ctl_l, buf, xfer_bytes);
                    if (err_bit != 0U) break;

                    if (lli.ctl_h & U380_DW_CTL_H_IOC_BLKTFR) {
                        ch_[ch].intstatus |= U380_DW_IRQ_BLOCK_TRF;
                    }
                    if (lli.ctl_h & U380_DW_CTL_H_LLI_LAST) {
                        ch_[ch].intstatus |= (U380_DW_IRQ_BLOCK_TRF | U380_DW_IRQ_DMA_TRF);
                        lli_done = true;
                        break;
                    }
                    cur_llp = lli.llp_l;
                }
                if (!lli_done && err_bit == 0U) {
                    err_bit = U380_DW_IRQ_LLI_INVALID_ERR;
                }
            }

            const double t_end_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            const bool aborted_by_reset = reset_pending_ || (reset_gen_ != start_reset_gen);
            if (!aborted_by_reset) {
                if (err_bit == U380_DW_IRQ_CH_ABORTED) {
                    if (ch_abort_req_[ch]) {
                        ch_[ch].intstatus |= U380_DW_IRQ_CH_ABORTED;
                    }
                    ++metrics_[ch].abort_cnt;
                } else if (err_bit != 0U) {
                    ch_[ch].intstatus |= err_bit;
                    ++metrics_[ch].err_cnt;
                } else {
                    ++metrics_[ch].xfers_done;
                }
                metrics_[ch].bytes_moved += xfer_bytes;
                metrics_[ch].last_done_ns = t_end_ns;
            }

            /* Physical quiesce complete: clear CHEN, CHABORT, and complete deferred RESET if last active */
            ch_abort_req_[ch]   = false;
            ch_disable_req_[ch] = false;
            ch_active_[ch]      = false;
            dmac_chen_         &= ~(1U << ch);
            dmac_chabort_      &= ~(1U << ch);

            if (reset_pending_) {
                bool any_still_active = false;
                for (uint32_t i = 0U; i < NUM_CHANS; ++i) {
                    if (ch_active_[i]) { any_still_active = true; break; }
                }
                if (!any_still_active) {
                    reset_pending_ = false;
                    reset_state();
                }
            }

            {
                std::ostringstream args;
                args << "{\"ch\":" << ch << ",\"bytes\":" << xfer_bytes
                     << ",\"lli\":" << llis_ran << ",\"err\":" << err_bit << "}";
                const std::string span_name = (err_bit == U380_DW_IRQ_CH_ABORTED)
                                                  ? ("DW_CH" + std::to_string(ch) + "_ABORT")
                                                  : (err_bit != 0U ? ("DW_CH" + std::to_string(ch) + "_ERR")
                                                                   : ("DW_CH" + std::to_string(ch) + "_" + std::to_string(xfer_bytes) + "B"));
                PerfettoTracer::instance().add_span(
                    TraceLane::DMA2_SGDMA, span_name, "dw_dma2",
                    t_start_ns, t_end_ns - t_start_ns, args.str());
            }

            irq_changed_.notify(sc_core::SC_ZERO_TIME);
        }
    }

    void chan0_worker() { chan_worker(0U); }
    void chan1_worker() { chan_worker(1U); }
    void chan2_worker() { chan_worker(2U); }
    void chan3_worker() { chan_worker(3U); }

    uint32_t burst_chunk_bytes_ = 256U;
    bool     hw_hs_16_if_ = true;
    uint32_t dmac_cfg_ = 0U;
    uint32_t dmac_chen_ = 0U;
    uint32_t dmac_chsusp_ = 0U;
    uint32_t dmac_chabort_ = 0U;
    bool     prev_irq_lvl_ = false;
    uint32_t irq_asserts_ = 0U;

    std::array<ChanRegs, NUM_CHANS>          ch_{};
    std::array<sc_core::sc_event, NUM_CHANS> ch_start_ev_;
    bool                                     reset_pending_ = false;
    uint32_t                                 reset_gen_ = 0U;
    std::array<bool, NUM_CHANS>              ch_active_{};
    std::array<bool, NUM_CHANS>              ch_abort_req_{};
    std::array<bool, NUM_CHANS>              ch_disable_req_{};
    std::array<DwChanMetrics, NUM_CHANS>     metrics_{};
    sc_core::sc_event                        irq_changed_;
};

}  // namespace u380
