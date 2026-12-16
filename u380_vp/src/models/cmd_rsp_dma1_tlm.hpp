#pragma once
/**
 * @file cmd_rsp_dma1_tlm.hpp
 * @brief V0.9.8 Universal DMA1 CMD/RSP Scheduler TLM-2.0 Model (Spec 09).
 *
 * Implements:
 *   - 128 B MMIO register map (u380_cmdq_regs_t, ID=0x43515331, ABI=1)
 *   - 32 B CMD / RSP rings in DLM or SRAM with uint32_t wrap-safe producer/consumer indices
 *   - Strict response-space invariant: (rsp_prod - rsp_cons) + inflight <= rsp_depth
 *   - Independent COPY (0x0001) and CSUM16 (0x0010) backends executing concurrently (OOO completion)
 *   - Priority arbitration (0=HIGH, 1=MED, 2=LOW; FIFO within same priority)
 *   - Full descriptor & range validation, AXI read/write/CMD-fetch/RSP-write fault isolation
 *   - QUIESCE / RESET lifecycle with queue_epoch propagation
 *   - Busy-mode active polling (IRQ_ARM=0) + idle arm-before-recheck IRQ & coalescing (IRQ_ARM=1)
 *   - Per-command lifecycle timestamps (t_publish..t_rsp_ready) & Perfetto trace spans
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <sstream>
#include <vector>

#include "perfetto_tracer.hpp"
#include "u380_cmd_rsp_ssot.h"
#include "u380_mem_map.hpp"
#include "../resume_latency_profiler.hpp"

namespace u380 {

struct CmdqTraceEntry {
    uint32_t cookie = 0;
    uint16_t opcode = 0;
    uint8_t  priority = 0;
    uint32_t status = 0;
    double   t_publish_ns = 0.0;
    double   t_accept_ns = 0.0;
    double   t_engine_start_ns = 0.0;
    double   t_engine_done_ns = 0.0;
    double   t_rsp_ready_ns = 0.0;
};

struct CmdqMetrics {
    uint64_t cmd_accepted = 0;
    uint64_t rsp_published = 0;
    uint64_t rsp_credit_stalls = 0;
    uint64_t inflight_stalls = 0;
    uint64_t bad_opcode_cnt = 0;
    uint64_t bad_desc_cnt = 0;
    uint64_t axi_err_cnt = 0;
    uint64_t aborted_cnt = 0;
    uint64_t irq_wakeup_cnt = 0;
    uint32_t peak_inflight = 0;
    uint32_t peak_rsp_depth = 0;
    std::vector<CmdqTraceEntry> traces;
};

class CmdRspDma1Tlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<CmdRspDma1Tlm>    cfg_sock;
    tlm_utils::simple_initiator_socket<CmdRspDma1Tlm> axi_sock;
    sc_core::sc_out<bool>                             irq_done;

    SC_HAS_PROCESS(CmdRspDma1Tlm);

    explicit CmdRspDma1Tlm(sc_core::sc_module_name name,
                           uint32_t max_inflight = U380_CMDQ_DEFAULT_MAX_INFLIGHT,
                           double engine_mhz = 200.0,
                           double copy_extra_ns = 0.0,
                           uint32_t init_idx = 0U)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_done("irq_done"),
          max_inflight_(std::clamp<uint32_t>(max_inflight, 1U, 16U)),
          engine_cycle_ns_(1000.0 / std::max(1.0, engine_mhz)),
          copy_extra_ns_(std::max(0.0, copy_extra_ns)),
          init_idx_(init_idx) {
        reset_regs_hard();
        cfg_sock.register_b_transport(this, &CmdRspDma1Tlm::cfg_b_transport);

        SC_THREAD(accept_thread);
        SC_THREAD(copy_worker_thread);
        SC_THREAD(csum_worker_thread);
        SC_THREAD(rsp_commit_thread);
        SC_THREAD(coalesce_timer_thread);
        SC_METHOD(drive_irq);
        sensitive << irq_changed_;
    }

    const CmdqMetrics& metrics() const { return metrics_; }
    void set_copy_extra_ns(double ns) { copy_extra_ns_ = std::max(0.0, ns); }
    void set_csum_extra_ns(double ns) { csum_extra_ns_ = std::max(0.0, ns); }
    void set_rsp_ready_observer(std::function<void(const CmdqRspReadyEvent&)> cb) const {
        rsp_ready_observer_ = std::move(cb);
    }

private:
    struct AcceptedCmd {
        u380_cmd_desc_t desc{};
        uint64_t        seq = 0;
        double          t_publish_ns = 0.0;
        double          t_accept_ns = 0.0;
    };

    struct PendingRsp {
        AcceptedCmd     ac{};
        u380_rsp_desc_t rsp{};
        double          t_eng_start_ns = 0.0;
        double          t_eng_done_ns = 0.0;
    };

    void reset_regs_hard() {
        std::memset(&regs_, 0, sizeof(regs_));
        regs_.id           = U380_CMDQ_ID_MAGIC;
        regs_.abi_version  = U380_CMDQ_ABI_VERSION;
        regs_.cap          = U380_CMDQ_DEFAULT_CAP;
        regs_.status       = U380_CMDQ_STAT_QUIESCED;
        regs_.max_inflight = max_inflight_;
        regs_.cmd_prod     = init_idx_;
        regs_.cmd_cons     = init_idx_;
        regs_.rsp_prod     = init_idx_;
        regs_.rsp_cons     = init_idx_;
        quiescing_         = false;
        inflight_          = 0;
        coalesce_armed_    = false;
        coalesce_fired_    = false;
        latched_irq_       = 0;
        copy_q_.clear();
        csum_q_.clear();
        rsp_commit_q_.clear();
    }

    uint32_t cmd_depth() const { return 1U << regs_.cmd_log2_depth; }
    uint32_t rsp_depth() const { return 1U << regs_.rsp_log2_depth; }
    uint32_t max_op_len() const { return 1U << U380_CMDQ_DEFAULT_MAX_LEN_LOG2; }

    bool rsp_nonempty() const { return regs_.rsp_prod != regs_.rsp_cons; }
    uint32_t rsp_pending_cnt() const { return regs_.rsp_prod - regs_.rsp_cons; }

    uint32_t compute_irq_status() const {
        uint32_t st = latched_irq_ & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED);
        if (rsp_nonempty()) st |= U380_CMDQ_IRQ_RSP_NONEMPTY;
        return st;
    }

    bool compute_irq_line() const {
        const uint32_t st = compute_irq_status();
        const uint32_t en = regs_.irq_enable;
        if ((st & en & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED)) != 0U) {
            return true;
        }
        if ((en & U380_CMDQ_IRQ_RSP_NONEMPTY) && (regs_.irq_arm & 1U) && rsp_nonempty()) {
            const uint32_t thr = (regs_.irq_threshold <= 1U) ? 1U : regs_.irq_threshold;
            if (rsp_pending_cnt() >= thr || coalesce_fired_) {
                return true;
            }
        }
        return false;
    }

    void drive_irq() {
        const bool lvl = compute_irq_line();
        if (lvl && !prev_irq_lvl_) {
            metrics_.irq_wakeup_cnt++;
        }
        prev_irq_lvl_ = lvl;
        irq_done.write(lvl);
    }

    void schedule_coalesce_if_needed() {
        if ((regs_.irq_arm & 1U) && rsp_nonempty() && regs_.irq_threshold > 1U &&
            rsp_pending_cnt() < regs_.irq_threshold && regs_.irq_timeout_cyc > 0U && !coalesce_armed_) {
            coalesce_armed_ = true;
            coalesce_start_ev_.notify(sc_core::SC_ZERO_TIME);
        }
    }

    void coalesce_timer_thread() {
        while (true) {
            wait(coalesce_start_ev_);
            const double timeout_ns = static_cast<double>(regs_.irq_timeout_cyc) * engine_cycle_ns_;
            if (timeout_ns > 0.0) {
                wait(sc_core::sc_time(timeout_ns, sc_core::SC_NS), coalesce_cancel_ev_);
            }
            if (coalesce_armed_ && (regs_.irq_arm & 1U) && rsp_nonempty()) {
                coalesce_fired_ = true;
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
            }
            coalesce_armed_ = false;
        }
    }

    bool validate_ring_cfg() const {
        if (regs_.cmd_log2_depth < U380_CMDQ_MIN_LOG2_DEPTH ||
            regs_.cmd_log2_depth > U380_CMDQ_MAX_LOG2_DEPTH) return false;
        if (regs_.rsp_log2_depth < U380_CMDQ_MIN_LOG2_DEPTH ||
            regs_.rsp_log2_depth > U380_CMDQ_MAX_LOG2_DEPTH) return false;
        if ((regs_.cmd_base & (U380_CMDQ_DESC_ALIGN - 1U)) != 0U) return false;
        if ((regs_.rsp_base & (U380_CMDQ_DESC_ALIGN - 1U)) != 0U) return false;
        const uint64_t cmd_end = static_cast<uint64_t>(regs_.cmd_base) + static_cast<uint64_t>(cmd_depth()) * 32ULL;
        const uint64_t rsp_end = static_cast<uint64_t>(regs_.rsp_base) + static_cast<uint64_t>(rsp_depth()) * 32ULL;
        if (cmd_end > 0x100000000ULL || rsp_end > 0x100000000ULL) return false;
        /* Rings must not overlap */
        if (regs_.cmd_base < rsp_end && regs_.rsp_base < cmd_end) return false;
        return true;
    }

    void raise_fault(uint32_t fault_bit, uint32_t cookie) {
        regs_.fault_status |= fault_bit;
        regs_.fault_cookie  = cookie;
        regs_.status       |= U380_CMDQ_STAT_FAULT;
        regs_.status       &= ~U380_CMDQ_STAT_RUNNING;
        latched_irq_       |= U380_CMDQ_IRQ_FAULT;
        irq_changed_.notify(sc_core::SC_ZERO_TIME);
    }

    void maybe_finish_quiesce() {
        if (quiescing_ && inflight_ == 0U) {
            quiescing_ = false;
            regs_.status &= ~U380_CMDQ_STAT_RUNNING;
            regs_.status |= U380_CMDQ_STAT_QUIESCED;
            latched_irq_ |= U380_CMDQ_IRQ_QUIESCED;
            irq_changed_.notify(sc_core::SC_ZERO_TIME);
        }
    }

    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        uint32_t* ptr      = reinterpret_cast<uint32_t*>(trans.get_data_ptr());

        if (off >= U380_CMDQ_REG_SPACE_BYTES || (off & 3U) != 0U || trans.get_data_length() != 4U) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            uint32_t val = 0U;
            if (off >= U380_CMDQ_REG_RESERVED_BASE) {
                val = 0U;
            } else if (off == U380_CMDQ_REG_IRQ_STATUS) {
                val = compute_irq_status();
            } else if (off == U380_CMDQ_REG_DOORBELL || off == U380_CMDQ_REG_IRQ_ACK) {
                val = 0U;
            } else {
                std::memcpy(&val, reinterpret_cast<const uint8_t*>(&regs_) + off, 4U);
            }
            *ptr = val;
        } else if (trans.is_write()) {
            wait(delay);
            delay = sc_core::SC_ZERO_TIME;
            const uint32_t val = *ptr;
            const bool running = (regs_.status & U380_CMDQ_STAT_RUNNING) != 0U;
            const bool quiesced = (regs_.status & U380_CMDQ_STAT_QUIESCED) != 0U;

            switch (off) {
            case U380_CMDQ_REG_CTRL: {
                if (val & U380_CMDQ_CTRL_RESET) {
                    if (inflight_ == 0U) {
                        const uint32_t saved_epoch = regs_.queue_epoch;
                        const uint32_t saved_cb = regs_.cmd_base;
                        const uint32_t saved_cd = regs_.cmd_log2_depth;
                        const uint32_t saved_rb = regs_.rsp_base;
                        const uint32_t saved_rd = regs_.rsp_log2_depth;
                        const uint32_t saved_ie = regs_.irq_enable;
                        reset_regs_hard();
                        regs_.queue_epoch    = saved_epoch;
                        regs_.cmd_base       = saved_cb;
                        regs_.cmd_log2_depth = saved_cd;
                        regs_.rsp_base       = saved_rb;
                        regs_.rsp_log2_depth = saved_rd;
                        regs_.irq_enable     = saved_ie;
                        coalesce_cancel_ev_.notify(sc_core::SC_ZERO_TIME);
                        irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    }
                    break;
                }
                if (val & U380_CMDQ_CTRL_QUIESCE) {
                    regs_.ctrl = val & ~U380_CMDQ_CTRL_ENABLE;
                    if (running || inflight_ > 0U) {
                        quiescing_ = true;
                        /* Abort any queued-not-started commands cleanly */
                        abort_pending_queues_ev_.notify(sc_core::SC_ZERO_TIME);
                        maybe_finish_quiesce();
                    } else {
                        regs_.status |= U380_CMDQ_STAT_QUIESCED;
                        latched_irq_ |= U380_CMDQ_IRQ_QUIESCED;
                        irq_changed_.notify(sc_core::SC_ZERO_TIME);
                    }
                    break;
                }
                if (val & U380_CMDQ_CTRL_ENABLE) {
                    if (regs_.status & U380_CMDQ_STAT_FAULT) {
                        /* Must RESET before re-enabling after FAULT */
                        break;
                    }
                    if (!validate_ring_cfg()) {
                        raise_fault(U380_CMDQ_FAULT_BAD_RING_CFG, 0U);
                        break;
                    }
                    regs_.ctrl = U380_CMDQ_CTRL_ENABLE;
                    regs_.status = U380_CMDQ_STAT_RUNNING;
                    quiescing_ = false;
                    accept_ev_.notify(sc_core::SC_ZERO_TIME);
                } else {
                    regs_.ctrl = 0U;
                    if (inflight_ == 0U) {
                        regs_.status &= ~U380_CMDQ_STAT_RUNNING;
                        regs_.status |= U380_CMDQ_STAT_QUIESCED;
                    } else {
                        quiescing_ = true;
                    }
                }
                break;
            }
            case U380_CMDQ_REG_QUEUE_EPOCH:
                if (!running && quiesced) regs_.queue_epoch = val;
                break;
            case U380_CMDQ_REG_CMD_BASE:
                if (!running) regs_.cmd_base = val;
                break;
            case U380_CMDQ_REG_CMD_LOG2_DEPTH:
                if (!running) regs_.cmd_log2_depth = val;
                break;
            case U380_CMDQ_REG_CMD_PROD:
                regs_.cmd_prod = val;
                last_publish_ns_ = sc_core::sc_time_stamp().to_seconds() * 1e9;
                accept_ev_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_RSP_BASE:
                if (!running) regs_.rsp_base = val;
                break;
            case U380_CMDQ_REG_RSP_LOG2_DEPTH:
                if (!running) regs_.rsp_log2_depth = val;
                break;
            case U380_CMDQ_REG_RSP_CONS:
                regs_.rsp_cons = val;
                if (!rsp_nonempty()) {
                    coalesce_fired_ = false;
                    coalesce_cancel_ev_.notify(sc_core::SC_ZERO_TIME);
                }
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                accept_ev_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_DOORBELL:
                if (val & 1U) {
                    last_publish_ns_ = sc_core::sc_time_stamp().to_seconds() * 1e9;
                    accept_ev_.notify(sc_core::SC_ZERO_TIME);
                }
                break;
            case U380_CMDQ_REG_IRQ_ENABLE:
                regs_.irq_enable = val & (U380_CMDQ_IRQ_RSP_NONEMPTY | U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED);
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_IRQ_ACK:
                /* W1C clearable faults/quiesced; RSP_NONEMPTY is always level-computed */
                latched_irq_ &= ~(val & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED));
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_IRQ_ARM:
                regs_.irq_arm = val & 1U;
                if (!(regs_.irq_arm & 1U)) {
                    coalesce_fired_ = false;
                    coalesce_cancel_ev_.notify(sc_core::SC_ZERO_TIME);
                } else {
                    schedule_coalesce_if_needed();
                }
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_IRQ_THRESHOLD:
                regs_.irq_threshold = val;
                schedule_coalesce_if_needed();
                irq_changed_.notify(sc_core::SC_ZERO_TIME);
                break;
            case U380_CMDQ_REG_IRQ_TIMEOUT_CYC:
                regs_.irq_timeout_cyc = val;
                break;
            default:
                /* RO / RESERVED registers ignore writes */
                break;
            }
        }

        delay += sc_core::sc_time(5.0, sc_core::SC_NS); /* 1 cyc MMIO */
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    bool axi_rw(bool is_write, uint32_t addr, uint8_t* buf, uint32_t len) {
        tlm::tlm_generic_payload tr;
        tr.set_command(is_write ? tlm::TLM_WRITE_COMMAND : tlm::TLM_READ_COMMAND);
        tr.set_address(addr);
        tr.set_data_ptr(buf);
        tr.set_data_length(len);
        tr.set_streaming_width(len);
        sc_core::sc_time d = sc_core::SC_ZERO_TIME;
        axi_sock->b_transport(tr, d);
        if (d > sc_core::SC_ZERO_TIME) {
            wait(d);
        }
        return !tr.is_response_error();
    }

    void publish_rsp(const AcceptedCmd& ac, const u380_rsp_desc_t& rsp,
                     double t_eng_start_ns, double t_eng_done_ns) {
        /* Enqueue onto single-writer RSP commit queue so concurrent COPY/CSUM/reject
         * completions never race on rsp_prod or overwrite the same RSP ring slot. */
        rsp_commit_q_.push_back(PendingRsp{ac, rsp, t_eng_start_ns, t_eng_done_ns});
        rsp_commit_ev_.notify(sc_core::SC_ZERO_TIME);
    }

    void rsp_commit_thread() {
        while (true) {
            if (rsp_commit_q_.empty()) {
                wait(rsp_commit_ev_);
                continue;
            }
            PendingRsp pr = rsp_commit_q_.front();
            rsp_commit_q_.pop_front();

            if (regs_.status & U380_CMDQ_STAT_FAULT) {
                if (inflight_ > 0U) inflight_--;
                accept_ev_.notify(sc_core::SC_ZERO_TIME);
                maybe_finish_quiesce();
                continue;
            }

            const uint32_t ridx = regs_.rsp_prod & (rsp_depth() - 1U);
            const uint32_t raddr = regs_.rsp_base + ridx * 32U;
            uint8_t raw[32];
            std::memcpy(raw, &pr.rsp, 32U);

            if (!axi_rw(true, raddr, raw, 32U)) {
                metrics_.axi_err_cnt++;
                if (inflight_ > 0U) inflight_--;
                raise_fault(U380_CMDQ_FAULT_RSP_WRITE_ERR, pr.rsp.cookie);
                accept_ev_.notify(sc_core::SC_ZERO_TIME);
                maybe_finish_quiesce();
                continue;
            }

            regs_.rsp_prod = regs_.rsp_prod + 1U;
            if (inflight_ > 0U) inflight_--;
            metrics_.rsp_published++;
            const uint32_t rdepth = rsp_pending_cnt();
            if (rdepth > metrics_.peak_rsp_depth) metrics_.peak_rsp_depth = rdepth;

            const double t_ready_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            if (rsp_ready_observer_) {
                rsp_ready_observer_(CmdqRspReadyEvent{
                    metrics_.rsp_published, regs_.rsp_prod, pr.rsp.queue_epoch, pr.rsp.cookie,
                    pr.ac.desc.opcode, pr.ac.desc.priority, pr.rsp.status, pr.rsp.completed_bytes,
                    pr.ac.t_publish_ns, pr.ac.t_accept_ns, pr.t_eng_start_ns, pr.t_eng_done_ns, t_ready_ns
                });
            }
            if (metrics_.traces.size() < 4096U) {
                metrics_.traces.push_back(CmdqTraceEntry{
                    pr.rsp.cookie, pr.ac.desc.opcode, pr.ac.desc.priority, pr.rsp.status,
                    pr.ac.t_publish_ns, pr.ac.t_accept_ns, pr.t_eng_start_ns, pr.t_eng_done_ns, t_ready_ns
                });
            }

            schedule_coalesce_if_needed();
            irq_changed_.notify(sc_core::SC_ZERO_TIME);
            accept_ev_.notify(sc_core::SC_ZERO_TIME);
            maybe_finish_quiesce();
        }
    }

    uint32_t validate_desc(const u380_cmd_desc_t& d, uint32_t& detail_out) const {
        detail_out = U380_RSP_DETAIL_NONE;
        if (d.flags != 0U) {
            detail_out = U380_RSP_DETAIL_UNKNOWN_FLAGS;
            return U380_RSP_BAD_DESC;
        }
        if (d.priority > U380_CMD_PRIO_MAX) {
            detail_out = U380_RSP_DETAIL_BAD_PRIO;
            return U380_RSP_BAD_DESC;
        }
        if (d.opcode != U380_CMD_OP_COPY && d.opcode != U380_CMD_OP_CSUM16) {
            return U380_RSP_BAD_OPCODE;
        }
        if (d.length == 0U) {
            detail_out = U380_RSP_DETAIL_ZERO_LEN;
            return U380_RSP_BAD_DESC;
        }
        if (d.length > max_op_len()) {
            detail_out = U380_RSP_DETAIL_LEN_OVER_MAX;
            return U380_RSP_BAD_DESC;
        }
        const uint64_t s_end = static_cast<uint64_t>(d.src_addr) + static_cast<uint64_t>(d.length);
        if (s_end > 0x100000000ULL) {
            detail_out = U380_RSP_DETAIL_ADDR_OVERFLOW;
            return U380_RSP_BAD_DESC;
        }
        if (d.opcode == U380_CMD_OP_COPY) {
            if (d.param0 != 0U || d.param1 != 0U) {
                detail_out = U380_RSP_DETAIL_BAD_PARAM;
                return U380_RSP_BAD_DESC;
            }
            const uint64_t d_end = static_cast<uint64_t>(d.dst_addr) + static_cast<uint64_t>(d.length);
            if (d_end > 0x100000000ULL) {
                detail_out = U380_RSP_DETAIL_ADDR_OVERFLOW;
                return U380_RSP_BAD_DESC;
            }
            if (d.src_addr < d_end && d.dst_addr < s_end) {
                detail_out = U380_RSP_DETAIL_OVERLAP_RANGE;
                return U380_RSP_BAD_DESC;
            }
        } else {
            /* CSUM16 */
            if (d.dst_addr != 0U || d.param1 != 0U) {
                detail_out = U380_RSP_DETAIL_BAD_PARAM;
                return U380_RSP_BAD_DESC;
            }
        }
        return U380_RSP_OK;
    }

    void accept_thread() {
        while (true) {
            wait(accept_ev_);
            while ((regs_.status & U380_CMDQ_STAT_RUNNING) && !quiescing_ &&
                   !(regs_.status & U380_CMDQ_STAT_FAULT)) {
                if (regs_.cmd_prod == regs_.cmd_cons) break;

                if (inflight_ >= max_inflight_) {
                    metrics_.inflight_stalls++;
                    break;
                }
                /* Enforce response-space invariant: unconsumed_rsp + inflight < rsp_depth */
                if ((rsp_pending_cnt() + inflight_) >= rsp_depth()) {
                    metrics_.rsp_credit_stalls++;
                    break;
                }

                const uint32_t cidx = regs_.cmd_cons & (cmd_depth() - 1U);
                const uint32_t caddr = regs_.cmd_base + cidx * 32U;
                uint8_t raw[32];
                if (!axi_rw(false, caddr, raw, 32U)) {
                    metrics_.axi_err_cnt++;
                    raise_fault(U380_CMDQ_FAULT_CMD_FETCH_ERR, 0U);
                    break;
                }
                /* Re-check running/quiesce after AXI fetch wait */
                if (!(regs_.status & U380_CMDQ_STAT_RUNNING) || quiescing_ ||
                    (regs_.status & U380_CMDQ_STAT_FAULT)) {
                    break;
                }

                AcceptedCmd ac;
                std::memcpy(&ac.desc, raw, 32U);
                ac.seq = ++accept_seq_;
                ac.t_publish_ns = last_publish_ns_;
                ac.t_accept_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;

                /* Reserve execution slot & RSP credit, advance CMD_CONS */
                regs_.cmd_cons = regs_.cmd_cons + 1U;
                inflight_++;
                metrics_.cmd_accepted++;
                if (inflight_ > metrics_.peak_inflight) metrics_.peak_inflight = inflight_;

                /* Immediate descriptor validation */
                uint32_t detail = U380_RSP_DETAIL_NONE;
                const uint32_t vstat = validate_desc(ac.desc, detail);
                if (vstat != U380_RSP_OK) {
                    if (vstat == U380_RSP_BAD_OPCODE) metrics_.bad_opcode_cnt++;
                    else metrics_.bad_desc_cnt++;
                    u380_rsp_desc_t rsp{};
                    rsp.cookie          = ac.desc.cookie;
                    rsp.queue_epoch     = ac.desc.queue_epoch;
                    rsp.status          = vstat;
                    rsp.completed_bytes = 0U;
                    rsp.result0         = 0U;
                    rsp.result1         = 0U;
                    rsp.engine_cycles   = 2U;
                    rsp.detail          = detail;
                    const double t_now = sc_core::sc_time_stamp().to_seconds() * 1e9;
                    publish_rsp(ac, rsp, t_now, t_now);
                    continue;
                }

                if (ac.desc.opcode == U380_CMD_OP_COPY) {
                    copy_q_.push_back(ac);
                    copy_ev_.notify(sc_core::SC_ZERO_TIME);
                } else {
                    csum_q_.push_back(ac);
                    csum_ev_.notify(sc_core::SC_ZERO_TIME);
                }
            }
        }
    }

    static AcceptedCmd pop_highest_prio(std::deque<AcceptedCmd>& q) {
        auto best = q.begin();
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (it->desc.priority < best->desc.priority) {
                best = it;
            }
        }
        AcceptedCmd out = *best;
        q.erase(best);
        return out;
    }

    void copy_worker_thread() {
        std::vector<uint8_t> buf;
        while (true) {
            if (copy_q_.empty()) {
                wait(copy_ev_ | abort_pending_queues_ev_);
                continue;
            }
            AcceptedCmd ac = pop_highest_prio(copy_q_);
            const double t_start = sc_core::sc_time_stamp().to_seconds() * 1e9;

            if (quiescing_) {
                metrics_.aborted_cnt++;
                u380_rsp_desc_t rsp{};
                rsp.cookie      = ac.desc.cookie;
                rsp.queue_epoch = ac.desc.queue_epoch;
                rsp.status      = U380_RSP_ABORTED;
                rsp.detail      = U380_RSP_DETAIL_QUIESCE_ABORT;
                publish_rsp(ac, rsp, t_start, t_start);
                continue;
            }

            const uint32_t total = ac.desc.length;
            buf.resize(std::min<uint32_t>(total, 256U));
            uint32_t done = 0U;
            uint32_t status = U380_RSP_OK;

            if (copy_extra_ns_ > 0.0) {
                wait(sc_core::sc_time(copy_extra_ns_, sc_core::SC_NS));
            }

            while (done < total) {
                const uint32_t chunk = std::min<uint32_t>(total - done, static_cast<uint32_t>(buf.size()));
                if (!axi_rw(false, ac.desc.src_addr + done, buf.data(), chunk)) {
                    status = U380_RSP_AXI_READ_ERR;
                    metrics_.axi_err_cnt++;
                    break;
                }
                if (!axi_rw(true, ac.desc.dst_addr + done, buf.data(), chunk)) {
                    status = U380_RSP_AXI_WRITE_ERR;
                    metrics_.axi_err_cnt++;
                    break;
                }
                done += chunk;
            }

            const double t_done = sc_core::sc_time_stamp().to_seconds() * 1e9;
            const uint32_t cyc = std::max<uint32_t>(1U, static_cast<uint32_t>(std::llround((t_done - t_start) / engine_cycle_ns_)));

            std::ostringstream args;
            args << "{\"cookie\":" << ac.desc.cookie << ",\"len\":" << total << ",\"st\":" << status << "}";
            PerfettoTracer::instance().add_span(
                TraceLane::DMA1_NAT, "CMDQ_COPY", "cmdq", t_start, std::max(1.0, t_done - t_start), args.str());

            u380_rsp_desc_t rsp{};
            rsp.cookie          = ac.desc.cookie;
            rsp.queue_epoch     = ac.desc.queue_epoch;
            rsp.status          = status;
            rsp.completed_bytes = done;
            rsp.result0         = 0U;
            rsp.result1         = 0U;
            rsp.engine_cycles   = cyc;
            rsp.detail          = (status == U380_RSP_OK) ? U380_RSP_DETAIL_NONE : status;
            publish_rsp(ac, rsp, t_start, t_done);
        }
    }

    void csum_worker_thread() {
        std::vector<uint8_t> buf;
        while (true) {
            if (csum_q_.empty()) {
                wait(csum_ev_ | abort_pending_queues_ev_);
                continue;
            }
            AcceptedCmd ac = pop_highest_prio(csum_q_);
            const double t_start = sc_core::sc_time_stamp().to_seconds() * 1e9;

            if (quiescing_) {
                metrics_.aborted_cnt++;
                u380_rsp_desc_t rsp{};
                rsp.cookie      = ac.desc.cookie;
                rsp.queue_epoch = ac.desc.queue_epoch;
                rsp.status      = U380_RSP_ABORTED;
                rsp.detail      = U380_RSP_DETAIL_QUIESCE_ABORT;
                publish_rsp(ac, rsp, t_start, t_start);
                continue;
            }

            const uint32_t total = ac.desc.length;
            buf.resize(total);
            uint32_t done = 0U;
            uint32_t status = U380_RSP_OK;

            while (done < total) {
                const uint32_t chunk = std::min<uint32_t>(total - done, 256U);
                if (!axi_rw(false, ac.desc.src_addr + done, buf.data() + done, chunk)) {
                    status = U380_RSP_AXI_READ_ERR;
                    metrics_.axi_err_cnt++;
                    break;
                }
                done += chunk;
            }

            uint32_t csum_res = 0U;
            const uint32_t compute_cyc = ((total + 3U) >> 2) + 4U;
            if (status == U380_RSP_OK) {
                wait(sc_core::sc_time(static_cast<double>(compute_cyc) * engine_cycle_ns_ + csum_extra_ns_, sc_core::SC_NS));
                csum_res = u380_cmdq_csum16_ref(buf.data(), total, ac.desc.param0);
            }

            const double t_done = sc_core::sc_time_stamp().to_seconds() * 1e9;
            const uint32_t cyc = std::max<uint32_t>(compute_cyc, static_cast<uint32_t>(std::llround((t_done - t_start) / engine_cycle_ns_)));

            std::ostringstream args;
            args << "{\"cookie\":" << ac.desc.cookie << ",\"len\":" << total << ",\"csum\":\"0x" << std::hex << csum_res << "\"}";
            PerfettoTracer::instance().add_span(
                TraceLane::DMA1_NAT, "CMDQ_CSUM16", "cmdq", t_start, std::max(1.0, t_done - t_start), args.str());

            u380_rsp_desc_t rsp{};
            rsp.cookie          = ac.desc.cookie;
            rsp.queue_epoch     = ac.desc.queue_epoch;
            rsp.status          = status;
            rsp.completed_bytes = done;
            rsp.result0         = csum_res;
            rsp.result1         = 0U;
            rsp.engine_cycles   = cyc;
            rsp.detail          = (status == U380_RSP_OK) ? U380_RSP_DETAIL_NONE : status;
            publish_rsp(ac, rsp, t_start, t_done);
        }
    }

    u380_cmdq_regs_t       regs_{};
    uint32_t               max_inflight_;
    double                 engine_cycle_ns_;
    double                 copy_extra_ns_ = 0.0;
    double                 csum_extra_ns_ = 0.0;
    uint32_t               init_idx_ = 0U;
    bool                   quiescing_ = false;
    uint32_t               inflight_ = 0;
    uint64_t               accept_seq_ = 0;
    double                 last_publish_ns_ = 0.0;
    uint32_t               latched_irq_ = 0;
    bool                   coalesce_armed_ = false;
    bool                   coalesce_fired_ = false;
    bool                   prev_irq_lvl_ = false;

    std::deque<AcceptedCmd> copy_q_;
    std::deque<AcceptedCmd> csum_q_;
    std::deque<PendingRsp>  rsp_commit_q_;
    CmdqMetrics             metrics_{};

    sc_core::sc_event      accept_ev_;
    sc_core::sc_event      copy_ev_;
    sc_core::sc_event      csum_ev_;
    sc_core::sc_event      rsp_commit_ev_;
    sc_core::sc_event      abort_pending_queues_ev_;
    sc_core::sc_event      coalesce_start_ev_;
    sc_core::sc_event      coalesce_cancel_ev_;
    sc_core::sc_event      irq_changed_;
    mutable std::function<void(const CmdqRspReadyEvent&)> rsp_ready_observer_;
};

}  // namespace u380
