#pragma once
/**
 * @file resume_latency_profiler.hpp
 * @brief V0.9.8 P2 Zero-Perturbation VP-Bypass Resume Latency Profiler.
 *
 * Pure VP-side observer (default OFF; activated only via --resume-profile <json>).
 * Observes production ELFs with zero firmware instrumentation, zero ILM/DLM/stack
 * overhead, and bit-identical product JSON output.
 *
 * Semantic boundaries observed on the unified SystemC simulation clock (200 MHz, 5 ns/cyc):
 *   - RSP_READY     : CmdRspDma1Tlm::rsp_commit_thread() immediately after 32B RSP AXI write
 *                     and regs_.rsp_prod++ (before irq_changed_ delta notification).
 *   - RSP_OBSERVED  : N22 CPU MMIO read of U380_CMDQ_REG_RSP_PROD returning rprod >= rsp_prod_after.
 *   - WAITER_READY  : N22 CPU DLM store setting dl_ctx_pool()[cid].state = SDI1_DL_CTX_READY (2)
 *                     after epoch/cookie/status/error checks in cmdq_handle_async_rsp().
 *   - RESUME_BEGIN  : N22 CPU inside drain_dl_miss_ready() reading dl_ctx_pool()[cid].eslot_idx
 *                     for a READY context on the pass that actually commits/resumes the packet.
 *   - DMA2_SUBMIT   : First DMA2 MMIO submit during active resume of cid (or post_comp for punt/err).
 *   - WIRE_DONE     : Physical USB/SDIO/Pure-L3 egress completion in FwSdioReplayHost by fid.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "cmdq_rsp_event.hpp"
#include "n22_rtc_sched.h"
#include "n22_sdio_abi.h"
#include "u380_cmd_rsp_ssot.h"
#include "u380_mem_map.hpp"

namespace u380 {

struct ElfSymInfo {
    uint32_t addr = 0;
    uint32_t size = 0;
    bool     found = false;
};

struct ResumeElfSymbols {
    ElfSymInfo g_n22_sched;
    ElfSymInfo g_dl_eslot_meta;
    ElfSymInfo g_cmdq_epoch;
    ElfSymInfo g_dl_miss_active_cnt;
    ElfSymInfo g_dl_miss_ready_cnt;
    ElfSymInfo g_sdio_wait_head;
    ElfSymInfo g_sdio_wait_tail;
    ElfSymInfo drain_dl_miss_ready;
    ElfSymInfo cmdq_reap_rsps;
    ElfSymInfo cmdq_handle_async_rsp;
    ElfSymInfo process_dl_batch;
    ElfSymInfo sdi1_task_high_reap;
    ElfSymInfo sdi1_task_high_dl;
    ElfSymInfo sdi1_task_med_ul;
    ElfSymInfo sdi1_task_low_diag;

    static uint16_t rd16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    }
    static uint32_t rd32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    static bool match_sym(const std::string& name, const char* base) {
        const size_t n = std::strlen(base);
        if (name == base) return true;
        if (name.size() > n && name.compare(0, n, base) == 0 && name[n] == '.') return true;
        return false;
    }

    bool load_from_elf(const std::string& elf_path) {
        std::ifstream f(elf_path, std::ios::binary | std::ios::ate);
        if (!f) return false;
        const std::streamsize sz = f.tellg();
        if (sz < 52) return false;
        f.seekg(0, std::ios::beg);
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) return false;

        if (buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F' || buf[4] != 1) {
            return false; /* Expect ELF32 */
        }
        const uint32_t e_shoff     = rd32(buf.data() + 32);
        const uint16_t e_shentsize = rd16(buf.data() + 46);
        const uint16_t e_shnum     = rd16(buf.data() + 48);
        if (e_shoff == 0 || e_shentsize < 40 || e_shnum == 0) return false;
        if (uint64_t(e_shoff) + uint64_t(e_shentsize) * e_shnum > buf.size()) return false;

        for (uint16_t i = 0; i < e_shnum; ++i) {
            const uint8_t* sh = buf.data() + e_shoff + uint64_t(i) * e_shentsize;
            const uint32_t sh_type = rd32(sh + 4);
            if (sh_type != 2U /* SHT_SYMTAB */) continue;

            const uint32_t sh_offset  = rd32(sh + 16);
            const uint32_t sh_size    = rd32(sh + 20);
            const uint32_t sh_link    = rd32(sh + 24);
            const uint32_t sh_entsize = rd32(sh + 36);
            if (sh_entsize < 16 || sh_link >= e_shnum) continue;
            if (uint64_t(sh_offset) + sh_size > buf.size()) continue;

            const uint8_t* str_sh  = buf.data() + e_shoff + uint64_t(sh_link) * e_shentsize;
            const uint32_t str_off = rd32(str_sh + 16);
            const uint32_t str_sz  = rd32(str_sh + 20);
            if (uint64_t(str_off) + str_sz > buf.size()) continue;

            const uint32_t count = sh_size / sh_entsize;
            for (uint32_t k = 0; k < count; ++k) {
                const uint8_t* sym = buf.data() + sh_offset + uint64_t(k) * sh_entsize;
                const uint32_t st_name  = rd32(sym + 0);
                const uint32_t st_value = rd32(sym + 4);
                const uint32_t st_size  = rd32(sym + 8);
                if (st_name >= str_sz) continue;
                const char* cname = reinterpret_cast<const char*>(buf.data() + str_off + st_name);
                const size_t max_len = str_sz - st_name;
                const void* nul = std::memchr(cname, '\0', max_len);
                if (!nul) continue;
                std::string name(cname);

                auto assign = [&](ElfSymInfo& dst, const char* target) {
                    if (!dst.found && match_sym(name, target)) {
                        dst.addr = st_value;
                        dst.size = st_size;
                        dst.found = true;
                    }
                };
                assign(g_n22_sched, "g_n22_sched");
                assign(g_dl_eslot_meta, "g_dl_eslot_meta");
                assign(g_cmdq_epoch, "g_cmdq_epoch");
                assign(g_dl_miss_active_cnt, "g_dl_miss_active_cnt");
                assign(g_dl_miss_ready_cnt, "g_dl_miss_ready_cnt");
                assign(g_sdio_wait_head, "g_sdio_wait_head");
                assign(g_sdio_wait_tail, "g_sdio_wait_tail");
                assign(drain_dl_miss_ready, "drain_dl_miss_ready");
                assign(cmdq_reap_rsps, "cmdq_reap_rsps");
                assign(cmdq_handle_async_rsp, "cmdq_handle_async_rsp");
                assign(process_dl_batch, "process_dl_batch");
                assign(sdi1_task_high_reap, "sdi1_task_high_reap");
                assign(sdi1_task_high_dl, "sdi1_task_high_dl");
                assign(sdi1_task_med_ul, "sdi1_task_med_ul");
                assign(sdi1_task_low_diag, "sdi1_task_low_diag");
            }
        }
        return g_n22_sched.found && g_dl_eslot_meta.found && drain_dl_miss_ready.found;
    }
};

struct ResumeLatencySample {
    /* Identity & generation contract */
    uint64_t rsp_seq = 0;
    uint32_t rsp_prod_after = 0;
    uint32_t queue_epoch = 0;
    uint32_t cookie = 0;
    uint32_t eslot_idx = 0;
    uint32_t eslot_gen = 0;
    uint32_t ctx_idx = 0xFFFFFFFFU;
    uint32_t ctx_gen = 0;
    uint32_t fid = 0xFFFFFFFFU;
    uint32_t batch_id = 0;
    uint16_t entry_idx = 0xFFFFU;
    uint16_t slot = 0xFFFFU;
    uint32_t dedup_waiter_idx = 0;
    bool     is_dedup_waiter = false;
    bool     is_sync_cmd = false;
    uint32_t rsp_status = 0;
    uint32_t rsp_completed_bytes = 0;
    std::string sample_kind = "normal"; /* normal | dedup | refetch | err | stale_drop | late_epoch | sync_refetch */

    /* Unified simulation timestamps (ns) */
    double t_park_ns = -1.0;
    double t_publish_ns = -1.0;
    double t_accept_ns = -1.0;
    double t_eng_start_ns = -1.0;
    double t_eng_done_ns = -1.0;
    double t_rsp_ready_ns = -1.0;
    double t_isr_enter_ns = -1.0;
    double t_isr_exit_ns = -1.0;
    double t_task_post_ns = -1.0;
    double t_task_dispatch_ns = -1.0;
    double t_rsp_observed_ns = -1.0;
    double t_waiter_ready_ns = -1.0;
    double t_first_drain_visit_ns = -1.0;
    double t_resume_begin_ns = -1.0;
    double t_refetch_start_ns = -1.0;
    double t_refetch_done_ns = -1.0;
    double t_dma2_submit_ns = -1.0;
    double t_ctx_release_ns = -1.0;
    double t_wire_done_ns = -1.0;

    /* CPU cycle cross-check (200 MHz sc_time/period_ns + ISS total_cycles) */
    uint64_t sim_cyc_at_ready = 0;
    uint64_t sim_cyc_at_observed = 0;
    uint64_t sim_cyc_at_waiter_ready = 0;
    uint64_t sim_cyc_at_resume_begin = 0;
    uint64_t iss_cyc_at_ready = 0;
    uint64_t iss_cyc_at_observed = 0;
    uint64_t iss_cyc_at_resume_begin = 0;

    /* Context & wait-reason attribution */
    std::string cpu_state_at_ready = "unknown"; /* busy | idle_wfi */
    uint32_t prio_at_ready = 0xFFU;
    uint32_t task_at_ready = 0xFFU;
    bool     sched_lock_at_ready = false;
    bool     irq_armed_at_ready = false;
    uint32_t dl_miss_active_at_ready = 0;
    uint32_t dl_miss_ready_at_ready = 0;
    uint32_t sdio_wait_pending_at_ready = 0;
    uint32_t observer_task = 0xFFU;
    uint32_t waiters_ahead_at_ready = 0;
    uint32_t sdio_defer_count = 0;
    bool     was_refetch = false;
    bool     in_trap_at_ready = false;
    double   sched_lock_overlap_ns = 0.0;
    std::string wait_reason_obs = "unknown";
    std::string wait_reason_resume = "unknown";
    std::string egress_kind = "none"; /* usb | sdio | pure_l3 | punt_or_err | none */
};

class ResumeLatencyProfiler {
public:
    static constexpr uint32_t kCtxCount = 16U;
    static constexpr uint32_t kCtxStride = 128U;
    static constexpr uint32_t kCtxPoolOff = U380_DLM_PKT_CTX_POOL_ADDR - N22_DLM_BASE;
    static constexpr uint32_t kCtxOffFid = 0U;
    static constexpr uint32_t kCtxOffBatchId = 4U;
    static constexpr uint32_t kCtxOffEntryIdx = 32U;
    static constexpr uint32_t kCtxOffSlot = 38U;
    static constexpr uint32_t kCtxOffState = 40U;
    static constexpr uint32_t kCtxOffEslotIdx = 41U;
    static constexpr uint32_t kCtxOffInvDirty = 48U;
    static constexpr uint32_t kCtxOffErrFlag = 49U;

    static constexpr uint8_t kCtxFree = 0U;
    static constexpr uint8_t kCtxWaitEntry = 1U;
    static constexpr uint8_t kCtxReady = 2U;

    ResumeLatencyProfiler(const std::string& elf_path,
                          const uint8_t* dlm_raw,
                          uint32_t dlm_size,
                          double period_ns,
                          uint32_t capacity = 65536U)
        : dlm_raw_(dlm_raw),
          dlm_size_(dlm_size),
          period_ns_(period_ns > 0.0 ? period_ns : 5.0),
          capacity_(capacity > 0U ? capacity : 1U) {
        symbols_loaded_ = syms_.load_from_elf(elf_path);
        samples_.reserve(std::min<uint32_t>(capacity_, 4096U));
        if (syms_.g_n22_sched.found && syms_.g_n22_sched.addr >= N22_DLM_BASE) {
            /* Exact RV32 ILP32E offsets inside n22_sched_t (tasks[8] = 8 * 16 B = 128 B) */
            sched_dlm_off_ = syms_.g_n22_sched.addr - N22_DLM_BASE;
            sched_cur_task_off_ = sched_dlm_off_ + 132U;
            sched_cur_prio_off_ = sched_dlm_off_ + 136U;
            sched_lock_cnt_off_ = sched_dlm_off_ + 140U;
            sched_ready_mask0_off_ = sched_dlm_off_ + 144U;
        }
        if (syms_.g_dl_eslot_meta.found && syms_.g_dl_eslot_meta.addr >= N22_DLM_BASE) {
            eslot_meta_dlm_off_ = syms_.g_dl_eslot_meta.addr - N22_DLM_BASE;
        }
        if (syms_.g_cmdq_epoch.found && syms_.g_cmdq_epoch.addr >= N22_DLM_BASE) {
            cmdq_epoch_dlm_off_ = syms_.g_cmdq_epoch.addr - N22_DLM_BASE;
        }
        if (syms_.g_dl_miss_active_cnt.found && syms_.g_dl_miss_active_cnt.addr >= N22_DLM_BASE) {
            miss_active_dlm_off_ = syms_.g_dl_miss_active_cnt.addr - N22_DLM_BASE;
        }
        if (syms_.g_dl_miss_ready_cnt.found && syms_.g_dl_miss_ready_cnt.addr >= N22_DLM_BASE) {
            miss_ready_dlm_off_ = syms_.g_dl_miss_ready_cnt.addr - N22_DLM_BASE;
        }
        if (syms_.g_sdio_wait_head.found && syms_.g_sdio_wait_head.addr >= N22_DLM_BASE) {
            sdio_wait_head_off_ = syms_.g_sdio_wait_head.addr - N22_DLM_BASE;
        }
        if (syms_.g_sdio_wait_tail.found && syms_.g_sdio_wait_tail.addr >= N22_DLM_BASE) {
            sdio_wait_tail_off_ = syms_.g_sdio_wait_tail.addr - N22_DLM_BASE;
        }
        ctx_state_shadow_.fill(kCtxFree);
        ctx_gen_.fill(0U);
        ctx_sample_idx_.fill(-1);
        eslot_gen_.fill(0U);
        eslot_waiter_cnt_.fill(0U);
        eslot_active_cookie_.fill(0U);
        eslot_rsp_sample_idx_.fill(-1);
    }

    std::function<bool()> is_active_fn;
    std::function<uint64_t()> iss_cycles_fn;

    void on_fetch(uint32_t pc) { last_pc_ = pc; }

    void on_trap_enter(double ts_ns) {
        in_trap_ = true;
        last_isr_enter_ns_ = ts_ns;
        for (size_t idx : pending_obs_indices_) {
            if (idx < samples_.size() && samples_[idx].t_isr_enter_ns < 0.0 &&
                ts_ns >= samples_[idx].t_rsp_ready_ns) {
                samples_[idx].t_isr_enter_ns = ts_ns;
            }
        }
    }

    void on_trap_exit(double ts_ns) {
        in_trap_ = false;
        last_isr_exit_ns_ = ts_ns;
        for (size_t idx : pending_obs_indices_) {
            if (idx < samples_.size() && samples_[idx].t_isr_enter_ns >= 0.0 &&
                samples_[idx].t_isr_exit_ns < 0.0 && ts_ns >= samples_[idx].t_isr_enter_ns) {
                samples_[idx].t_isr_exit_ns = ts_ns;
            }
        }
    }

    void on_rsp_ready(const CmdqRspReadyEvent& ev) {
        const double t_now = ev.t_rsp_ready_ns;
        const bool is_sync = (ev.cookie & 0x80000000U) != 0U;
        const uint32_t eidx = ev.cookie & 0x0FU;
        const uint32_t cur_epoch = read_dlm_u32(cmdq_epoch_dlm_off_, 1U);
        const uint32_t cur_prio  = read_dlm_u32(sched_cur_prio_off_, 0xFFU);
        const uint32_t cur_task  = read_dlm_u32(sched_cur_task_off_, 0xFFU);
        const uint32_t lock_cnt  = read_dlm_u32(sched_lock_cnt_off_, 0U);
        const bool active = is_active_fn ? is_active_fn() : true;
        const uint64_t iss_cyc = iss_cycles_fn ? iss_cycles_fn() : 0ULL;
        const uint64_t sim_cyc = static_cast<uint64_t>(std::llround(t_now / period_ns_));
        const uint32_t miss_act = read_dlm_u8(miss_active_dlm_off_, 0U);
        const uint32_t miss_rdy = read_dlm_u8(miss_ready_dlm_off_, 0U);
        const uint32_t sdio_h = read_dlm_u32(sdio_wait_head_off_, 0U);
        const uint32_t sdio_t = read_dlm_u32(sdio_wait_tail_off_, 0U);

        /* Record sync CMDQ completion separately: distinguish DL resume refetch vs normal UL sync lookup */
        if (is_sync) {
            const bool is_dl_refetch = (active_resume_cid_ < kCtxCount) &&
                                       (cur_task == 1U || in_func(last_pc_, syms_.drain_dl_miss_ready));
            if (is_dl_refetch) {
                int sidx = ctx_sample_idx_[active_resume_cid_];
                if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                    samples_[sidx].was_refetch = true;
                    samples_[sidx].t_refetch_done_ns = t_now;
                    if (samples_[sidx].sample_kind == "normal" || samples_[sidx].sample_kind == "dedup") {
                        samples_[sidx].sample_kind = "refetch";
                    }
                }
            }
            if (ev.status != U380_RSP_OK) {
                ++err_rsp_count_;
            } else if (is_dl_refetch) {
                ++refetch_count_;
            } else {
                ++sync_ul_lookup_count_;
            }
            /* Store standalone sync sample with accurate attribution */
            if (samples_.size() < capacity_) {
                ResumeLatencySample s;
                s.rsp_seq = ev.rsp_seq;
                s.rsp_prod_after = ev.rsp_prod_after;
                s.queue_epoch = ev.queue_epoch;
                s.cookie = ev.cookie;
                s.eslot_idx = eidx;
                s.is_sync_cmd = true;
                s.rsp_status = ev.status;
                s.rsp_completed_bytes = ev.completed_bytes;
                if (ev.status != U380_RSP_OK) {
                    s.sample_kind = "err";
                } else if (is_dl_refetch) {
                    s.sample_kind = "sync_refetch";
                } else {
                    s.sample_kind = (cur_task == 2U) ? "sync_ul_lookup" : "sync_other_lookup";
                }
                s.t_publish_ns = ev.t_publish_ns;
                s.t_accept_ns = ev.t_accept_ns;
                s.t_eng_start_ns = ev.t_eng_start_ns;
                s.t_eng_done_ns = ev.t_eng_done_ns;
                s.t_rsp_ready_ns = t_now;
                s.sim_cyc_at_ready = sim_cyc;
                s.iss_cyc_at_ready = iss_cyc;
                s.cpu_state_at_ready = active ? "busy" : "idle_wfi";
                s.prio_at_ready = cur_prio;
                s.task_at_ready = cur_task;
                s.sched_lock_at_ready = (lock_cnt > 0U);
                s.irq_armed_at_ready = irq_armed_;
                s.in_trap_at_ready = in_trap_;
                if (is_dl_refetch && active_resume_cid_ < kCtxCount) {
                    int pidx = ctx_sample_idx_[active_resume_cid_];
                    if (pidx >= 0 && static_cast<size_t>(pidx) < samples_.size()) {
                        s.fid = samples_[pidx].fid;
                        s.entry_idx = samples_[pidx].entry_idx;
                        s.ctx_idx = active_resume_cid_;
                        s.ctx_gen = samples_[pidx].ctx_gen;
                    }
                }
                size_t idx = samples_.size();
                samples_.push_back(std::move(s));
                pending_obs_indices_.push_back(idx);
            } else {
                ++overflow_dropped_;
            }
            return;
        }

        /* Async DL entry fetch response: find all parked waiters for (eidx, cookie) */
        const bool is_late_epoch = (ev.queue_epoch != cur_epoch);
        const bool is_cookie_mismatch = (eidx >= kCtxCount) || (eslot_active_cookie_[eidx] != ev.cookie);
        const bool is_err = (ev.status != U380_RSP_OK || ev.completed_bytes != sizeof(nat_hot_entry_t));

        std::vector<size_t> matched_waiters;
        if (!is_late_epoch && !is_cookie_mismatch) {
            for (uint32_t cid = 0U; cid < kCtxCount; ++cid) {
                int sidx = ctx_sample_idx_[cid];
                if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                    auto& s = samples_[sidx];
                    if (s.eslot_idx == eidx && s.eslot_gen == eslot_gen_[eidx] &&
                        s.cookie == ev.cookie && s.t_rsp_ready_ns < 0.0) {
                        matched_waiters.push_back(static_cast<size_t>(sidx));
                    }
                }
            }
        }

        if (matched_waiters.empty()) {
            /* Late epoch, stale drop, or unmatched async response */
            if (is_late_epoch) ++late_epoch_count_;
            else if (is_cookie_mismatch) ++stale_drop_count_;
            else ++unmatched_rsp_count_;

            if (samples_.size() < capacity_) {
                ResumeLatencySample s;
                s.rsp_seq = ev.rsp_seq;
                s.rsp_prod_after = ev.rsp_prod_after;
                s.queue_epoch = ev.queue_epoch;
                s.cookie = ev.cookie;
                s.eslot_idx = eidx;
                s.eslot_gen = (eidx < kCtxCount) ? eslot_gen_[eidx] : 0U;
                s.rsp_status = ev.status;
                s.rsp_completed_bytes = ev.completed_bytes;
                s.sample_kind = is_late_epoch ? "late_epoch" : (is_err ? "err" : "stale_drop");
                s.t_publish_ns = ev.t_publish_ns;
                s.t_accept_ns = ev.t_accept_ns;
                s.t_eng_start_ns = ev.t_eng_start_ns;
                s.t_eng_done_ns = ev.t_eng_done_ns;
                s.t_rsp_ready_ns = t_now;
                s.sim_cyc_at_ready = sim_cyc;
                s.iss_cyc_at_ready = iss_cyc;
                s.cpu_state_at_ready = active ? "busy" : "idle_wfi";
                s.prio_at_ready = cur_prio;
                s.task_at_ready = cur_task;
                s.sched_lock_at_ready = (lock_cnt > 0U);
                s.irq_armed_at_ready = irq_armed_;
                s.in_trap_at_ready = in_trap_;
                size_t idx = samples_.size();
                samples_.push_back(std::move(s));
                pending_obs_indices_.push_back(idx);
            } else {
                ++overflow_dropped_;
            }
            return;
        }

        if (is_err) ++err_rsp_count_;
        eslot_rsp_sample_idx_[eidx] = static_cast<int>(matched_waiters[0]);

        for (size_t idx : matched_waiters) {
            auto& s = samples_[idx];
            s.rsp_seq = ev.rsp_seq;
            s.rsp_prod_after = ev.rsp_prod_after;
            s.queue_epoch = ev.queue_epoch;
            s.rsp_status = ev.status;
            s.rsp_completed_bytes = ev.completed_bytes;
            if (is_err) s.sample_kind = "err";
            s.t_publish_ns = ev.t_publish_ns;
            s.t_accept_ns = ev.t_accept_ns;
            s.t_eng_start_ns = ev.t_eng_start_ns;
            s.t_eng_done_ns = ev.t_eng_done_ns;
            s.t_rsp_ready_ns = t_now;
            s.sim_cyc_at_ready = sim_cyc;
            s.iss_cyc_at_ready = iss_cyc;
            s.cpu_state_at_ready = active ? "busy" : "idle_wfi";
            s.prio_at_ready = cur_prio;
            s.task_at_ready = cur_task;
            s.sched_lock_at_ready = (lock_cnt > 0U);
            s.irq_armed_at_ready = irq_armed_;
            s.in_trap_at_ready = in_trap_;
            s.dl_miss_active_at_ready = miss_act;
            s.dl_miss_ready_at_ready = miss_rdy;
            s.sdio_wait_pending_at_ready = sdio_t - sdio_h;
            s.wait_reason_obs = classify_obs_reason(active, in_trap_, cur_prio, cur_task, lock_cnt > 0U);
            pending_obs_indices_.push_back(idx);
        }
    }

    void on_cmdq_mmio(uint32_t reg_off, bool is_write, uint32_t val, double before_ns, double after_ns) {
        if (is_write) {
            if (reg_off == U380_CMDQ_REG_IRQ_ARM) {
                irq_armed_ = (val & 1U) != 0U;
            }
            return;
        }
        if (reg_off == U380_CMDQ_REG_RSP_PROD && !pending_obs_indices_.empty()) {
            const uint32_t cur_task = read_dlm_u32(sched_cur_task_off_, 0xFFU);
            const uint64_t iss_cyc = iss_cycles_fn ? iss_cycles_fn() : 0ULL;
            const uint64_t sim_cyc = static_cast<uint64_t>(std::llround(after_ns / period_ns_));
            std::vector<size_t> remaining;
            remaining.reserve(pending_obs_indices_.size());
            for (size_t idx : pending_obs_indices_) {
                if (idx >= samples_.size()) continue;
                auto& s = samples_[idx];
                if (static_cast<int32_t>(val - s.rsp_prod_after) >= 0) {
                    s.t_rsp_observed_ns = after_ns;
                    s.sim_cyc_at_observed = sim_cyc;
                    s.iss_cyc_at_observed = iss_cyc;
                    s.observer_task = cur_task;
                    s.sched_lock_overlap_ns = compute_lock_overlap(s.t_rsp_ready_ns, after_ns);

                } else {
                    remaining.push_back(idx);
                }
            }
            pending_obs_indices_.swap(remaining);
            (void)before_ns;
        }
    }

    void on_dma2_mmio(uint32_t reg_off, bool is_write, double after_ns) {
        (void)reg_off;
        if (!is_write) return;
        if (active_resume_cid_ < kCtxCount) {
            int sidx = ctx_sample_idx_[active_resume_cid_];
            if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                auto& s = samples_[sidx];
                if (s.t_dma2_submit_ns < 0.0 && s.t_resume_begin_ns >= 0.0) {
                    s.t_dma2_submit_ns = after_ns;
                }
            }
        }
    }

    void on_dlm_access(uint32_t off, uint32_t len, const uint8_t* /*data*/, bool is_write, double ts_ns) {
        /* 1. Scheduler lock / dispatch / post tracking */
        if (is_write && sched_dlm_off_ != 0xFFFFFFFFU) {
            if (off == sched_lock_cnt_off_ && len == 4U) {
                const uint32_t v = read_dlm_u32(sched_lock_cnt_off_, 0U);
                if (v > 0U && !sched_lock_open_) {
                    sched_lock_open_ = true;
                    sched_lock_start_ns_ = ts_ns;
                } else if (v == 0U && sched_lock_open_) {
                    sched_lock_open_ = false;
                    if (ts_ns >= sched_lock_start_ns_) {
                        if (lock_intervals_.size() < 262144U) {
                            lock_intervals_.push_back({sched_lock_start_ns_, ts_ns});
                        }
                    }
                }
            } else if (off == sched_ready_mask0_off_ && len == 4U) {
                const uint32_t v = read_dlm_u32(sched_ready_mask0_off_, 0U);
                if (v != 0U) {
                    for (size_t idx : pending_obs_indices_) {
                        if (idx < samples_.size() && samples_[idx].t_task_post_ns < 0.0 &&
                            ts_ns >= samples_[idx].t_rsp_ready_ns) {
                            samples_[idx].t_task_post_ns = ts_ns;
                        }
                    }
                }
            } else if (off == sched_cur_task_off_ && len == 4U) {
                const uint32_t tid = read_dlm_u32(sched_cur_task_off_, 0xFFU);
                if (tid != 1U) active_resume_cid_ = 0xFFFFFFFFU;
                if (tid == 0U || tid == 1U) { /* HIGH_REAP or HIGH_DL */
                    for (size_t idx : pending_obs_indices_) {
                        if (idx < samples_.size() && samples_[idx].t_task_dispatch_ns < 0.0 &&
                            ts_ns >= samples_[idx].t_rsp_ready_ns) {
                            samples_[idx].t_task_dispatch_ns = ts_ns;
                        }
                    }
                }
            }
        }

        /* 2. Context pool tracking (16 x 128B at kCtxPoolOff) */
        if (off >= kCtxPoolOff && off < kCtxPoolOff + kCtxCount * kCtxStride) {
            const uint32_t rel = off - kCtxPoolOff;
            const uint32_t cid = rel / kCtxStride;
            const uint32_t in_ctx = rel % kCtxStride;
            const uint32_t ctx_base = kCtxPoolOff + cid * kCtxStride;

            if (is_write) {
                /* Check if store touches c->state (offset 40) */
                if (in_ctx <= kCtxOffState && (in_ctx + len) > kCtxOffState) {
                    const uint8_t new_st = dlm_raw_[ctx_base + kCtxOffState];
                    const uint8_t old_st = ctx_state_shadow_[cid];
                    ctx_state_shadow_[cid] = new_st;
                    handle_ctx_state_change(cid, old_st, new_st, ts_ns);
                }
            } else {
                /* Genuine RESUME_BEGIN: first metadata read of READY context in drain_dl_miss_ready */
                const bool touches_meta =
                    (in_ctx <= kCtxOffEslotIdx && (in_ctx + len) > kCtxOffEslotIdx) ||
                    (in_ctx <= 48U && (in_ctx + len) > 48U) ||
                    (in_ctx <= 49U && (in_ctx + len) > 49U) ||
                    (in_ctx <= kCtxOffEntryIdx && (in_ctx + len) > kCtxOffEntryIdx);
                if (ctx_state_shadow_[cid] == kCtxReady && touches_meta &&
                    in_func(last_pc_, syms_.drain_dl_miss_ready)) {
                    int sidx = ctx_sample_idx_[cid];
                    if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                        auto& s = samples_[sidx];
                        /* Treat reads of the same cid in the same drain pass as one resume_begin */
                        if (active_resume_cid_ != cid || (ts_ns - s.t_resume_begin_ns) > 500.0) {
                            if (s.t_first_drain_visit_ns < 0.0) {
                                s.t_first_drain_visit_ns = ts_ns;
                            } else {
                                s.sdio_defer_count++;
                            }
                            s.t_resume_begin_ns = ts_ns;
                            s.t_dma2_submit_ns = -1.0;
                            s.sim_cyc_at_resume_begin = static_cast<uint64_t>(std::llround(ts_ns / period_ns_));
                            s.iss_cyc_at_resume_begin = iss_cycles_fn ? iss_cycles_fn() : 0ULL;
                            active_resume_cid_ = cid;
                        }
                    }
                }
            }
        }
    }

    void on_comp_posted(uint32_t fid, uint32_t action_code, double /*ts_ns*/) {
        auto it = fid_to_sample_.find(fid);
        if (it == fid_to_sample_.end()) return;
        size_t sidx = it->second;
        if (sidx >= samples_.size()) return;
        auto& s = samples_[sidx];
        if (action_code != SDI1_ACT_DL_DMA_HIT) {
            s.egress_kind = "punt_or_err";
        }
    }

    void on_wire_done(uint32_t fid, const char* kind, double ts_ns) {
        auto it = fid_to_sample_.find(fid);
        if (it == fid_to_sample_.end()) return;
        size_t sidx = it->second;
        if (sidx >= samples_.size()) return;
        auto& s = samples_[sidx];
        if (s.t_wire_done_ns < 0.0) {
            s.t_wire_done_ns = ts_ns;
            s.egress_kind = kind;
        }
    }

    std::string dump_json(const std::string& elf_path, double sim_mhz) {
        for (uint32_t cid = 0U; cid < kCtxCount; ++cid) {
            if (ctx_state_shadow_[cid] != kCtxFree) {
                ++unclosed_waiter_count_;
            }
        }

        std::vector<double> ready_to_obs_all, ready_to_obs_busy, ready_to_obs_idle;
        std::vector<double> obs_to_wready_all, wready_to_resume_all, ready_to_resume_all;
        std::vector<double> ready_to_resume_busy, ready_to_resume_idle;
        std::vector<double> resume_to_dma2_all, resume_to_wire_all;
        std::unordered_map<std::string, uint32_t> obs_reason_hist, resume_reason_hist, kind_hist;

        std::ostringstream samples_ss;
        samples_ss << "[";
        for (size_t i = 0; i < samples_.size(); ++i) {
            auto& s = samples_[i];
            ++kind_hist[s.sample_kind];
            const bool is_normal_or_dedup = (s.sample_kind == "normal" || s.sample_kind == "dedup" || s.sample_kind == "refetch");

            double seg_r2o = -1.0, seg_o2w = -1.0, seg_w2r = -1.0, seg_r2r = -1.0, seg_r2d = -1.0, seg_r2wire = -1.0;
            if (s.t_rsp_ready_ns >= 0.0 && s.t_rsp_observed_ns >= 0.0) {
                seg_r2o = (s.t_rsp_observed_ns - s.t_rsp_ready_ns) * 1e-3;
                if (seg_r2o < -1e-6) ++negative_interval_count_;
            } else if (s.t_rsp_ready_ns >= 0.0 && is_normal_or_dedup) {
                ++missing_pair_count_;
            }

            if (s.t_rsp_observed_ns >= 0.0 && s.t_waiter_ready_ns >= 0.0) {
                seg_o2w = (s.t_waiter_ready_ns - s.t_rsp_observed_ns) * 1e-3;
                if (seg_o2w < -1e-6) ++negative_interval_count_;
            } else if (is_normal_or_dedup) {
                ++missing_pair_count_;
            }

            if (s.t_waiter_ready_ns >= 0.0 && s.t_resume_begin_ns >= 0.0) {
                seg_w2r = (s.t_resume_begin_ns - s.t_waiter_ready_ns) * 1e-3;
                if (seg_w2r < -1e-6) ++negative_interval_count_;
            } else if (is_normal_or_dedup) {
                ++missing_pair_count_;
            }

            if (s.t_rsp_ready_ns >= 0.0 && s.t_resume_begin_ns >= 0.0) {
                seg_r2r = (s.t_resume_begin_ns - s.t_rsp_ready_ns) * 1e-3;
                if (seg_r2r < -1e-6) ++negative_interval_count_;
            }

            if (s.t_resume_begin_ns >= 0.0 && s.t_dma2_submit_ns >= 0.0) {
                seg_r2d = (s.t_dma2_submit_ns - s.t_resume_begin_ns) * 1e-3;
                if (seg_r2d < -1e-6) ++negative_interval_count_;
            }
            if (s.t_resume_begin_ns >= 0.0 && s.t_wire_done_ns >= 0.0) {
                seg_r2wire = (s.t_wire_done_ns - s.t_resume_begin_ns) * 1e-3;
                if (seg_r2wire < -1e-6) ++negative_interval_count_;
            }

            if (is_normal_or_dedup) {
                s.wait_reason_resume = classify_resume_reason(s);
                ++obs_reason_hist[s.wait_reason_obs];
                ++resume_reason_hist[s.wait_reason_resume];
                if (seg_r2o >= 0.0) {
                    ready_to_obs_all.push_back(seg_r2o);
                    if (s.cpu_state_at_ready == "idle_wfi") ready_to_obs_idle.push_back(seg_r2o);
                    else ready_to_obs_busy.push_back(seg_r2o);
                }
                if (seg_o2w >= 0.0) obs_to_wready_all.push_back(seg_o2w);
                if (seg_w2r >= 0.0) wready_to_resume_all.push_back(seg_w2r);
                if (seg_r2r >= 0.0) {
                    ready_to_resume_all.push_back(seg_r2r);
                    if (s.cpu_state_at_ready == "idle_wfi") ready_to_resume_idle.push_back(seg_r2r);
                    else ready_to_resume_busy.push_back(seg_r2r);
                }
                if (seg_r2d >= 0.0) resume_to_dma2_all.push_back(seg_r2d);
                if (seg_r2wire >= 0.0) resume_to_wire_all.push_back(seg_r2wire);
            }

            if (i > 0) samples_ss << ",";
            samples_ss << "{"
                << "\"rsp_seq\":" << s.rsp_seq
                << ",\"rsp_prod_after\":" << s.rsp_prod_after
                << ",\"queue_epoch\":" << s.queue_epoch
                << ",\"cookie\":" << s.cookie
                << ",\"eslot_idx\":" << s.eslot_idx
                << ",\"eslot_gen\":" << s.eslot_gen
                << ",\"ctx_idx\":" << s.ctx_idx
                << ",\"ctx_gen\":" << s.ctx_gen
                << ",\"fid\":" << s.fid
                << ",\"batch_id\":" << s.batch_id
                << ",\"entry_idx\":" << s.entry_idx
                << ",\"slot\":" << s.slot
                << ",\"dedup_waiter_idx\":" << s.dedup_waiter_idx
                << ",\"is_dedup_waiter\":" << (s.is_dedup_waiter ? "true" : "false")
                << ",\"is_sync_cmd\":" << (s.is_sync_cmd ? "true" : "false")
                << ",\"rsp_status\":" << s.rsp_status
                << ",\"rsp_completed_bytes\":" << s.rsp_completed_bytes
                << ",\"sample_kind\":" << json_str(s.sample_kind)
                << ",\"t_park_us\":" << json_num(ns_to_us(s.t_park_ns))
                << ",\"t_publish_us\":" << json_num(ns_to_us(s.t_publish_ns))
                << ",\"t_accept_us\":" << json_num(ns_to_us(s.t_accept_ns))
                << ",\"t_eng_start_us\":" << json_num(ns_to_us(s.t_eng_start_ns))
                << ",\"t_eng_done_us\":" << json_num(ns_to_us(s.t_eng_done_ns))
                << ",\"t_rsp_ready_us\":" << json_num(ns_to_us(s.t_rsp_ready_ns))
                << ",\"t_isr_enter_us\":" << json_num(ns_to_us(s.t_isr_enter_ns))
                << ",\"t_isr_exit_us\":" << json_num(ns_to_us(s.t_isr_exit_ns))
                << ",\"t_task_post_us\":" << json_num(ns_to_us(s.t_task_post_ns))
                << ",\"t_task_dispatch_us\":" << json_num(ns_to_us(s.t_task_dispatch_ns))
                << ",\"t_rsp_observed_us\":" << json_num(ns_to_us(s.t_rsp_observed_ns))
                << ",\"t_waiter_ready_us\":" << json_num(ns_to_us(s.t_waiter_ready_ns))
                << ",\"t_first_drain_visit_us\":" << json_num(ns_to_us(s.t_first_drain_visit_ns))
                << ",\"t_resume_begin_us\":" << json_num(ns_to_us(s.t_resume_begin_ns))
                << ",\"t_refetch_done_us\":" << json_num(ns_to_us(s.t_refetch_done_ns))
                << ",\"t_dma2_submit_us\":" << json_num(ns_to_us(s.t_dma2_submit_ns))
                << ",\"t_ctx_release_us\":" << json_num(ns_to_us(s.t_ctx_release_ns))
                << ",\"t_wire_done_us\":" << json_num(ns_to_us(s.t_wire_done_ns))
                << ",\"seg_ready_to_observed_us\":" << json_num(seg_r2o)
                << ",\"seg_observed_to_waiter_ready_us\":" << json_num(seg_o2w)
                << ",\"seg_waiter_ready_to_resume_us\":" << json_num(seg_w2r)
                << ",\"seg_ready_to_resume_us\":" << json_num(seg_r2r)
                << ",\"seg_resume_to_dma2_submit_us\":" << json_num(seg_r2d)
                << ",\"seg_resume_to_wire_done_us\":" << json_num(seg_r2wire)
                << ",\"sim_cyc_at_ready\":" << s.sim_cyc_at_ready
                << ",\"sim_cyc_at_observed\":" << s.sim_cyc_at_observed
                << ",\"sim_cyc_at_waiter_ready\":" << s.sim_cyc_at_waiter_ready
                << ",\"sim_cyc_at_resume_begin\":" << s.sim_cyc_at_resume_begin
                << ",\"iss_cyc_at_ready\":" << s.iss_cyc_at_ready
                << ",\"iss_cyc_at_observed\":" << s.iss_cyc_at_observed
                << ",\"iss_cyc_at_resume_begin\":" << s.iss_cyc_at_resume_begin
                << ",\"cpu_state_at_ready\":" << json_str(s.cpu_state_at_ready)
                << ",\"prio_at_ready\":" << s.prio_at_ready
                << ",\"task_at_ready\":" << s.task_at_ready
                << ",\"sched_lock_at_ready\":" << (s.sched_lock_at_ready ? "true" : "false")
                << ",\"irq_armed_at_ready\":" << (s.irq_armed_at_ready ? "true" : "false")
                << ",\"in_trap_at_ready\":" << (s.in_trap_at_ready ? "true" : "false")
                << ",\"dl_miss_active_at_ready\":" << s.dl_miss_active_at_ready
                << ",\"dl_miss_ready_at_ready\":" << s.dl_miss_ready_at_ready
                << ",\"sdio_wait_pending_at_ready\":" << s.sdio_wait_pending_at_ready
                << ",\"observer_task\":" << s.observer_task
                << ",\"waiters_ahead_at_ready\":" << s.waiters_ahead_at_ready
                << ",\"sdio_defer_count\":" << s.sdio_defer_count
                << ",\"was_refetch\":" << (s.was_refetch ? "true" : "false")
                << ",\"sched_lock_overlap_us\":" << json_num(s.sched_lock_overlap_ns * 1e-3)
                << ",\"wait_reason_obs\":" << json_str(s.wait_reason_obs)
                << ",\"wait_reason_resume\":" << json_str(s.wait_reason_resume)
                << ",\"egress_kind\":" << json_str(s.egress_kind)
                << "}";
        }
        samples_ss << "]";

        const bool integrity_ok = symbols_loaded_ && overflow_dropped_ == 0U &&
                                  negative_interval_count_ == 0U && missing_pair_count_ == 0U &&
                                  unclosed_waiter_count_ == 0U && unmatched_rsp_count_ == 0U;

        std::ostringstream out;
        out << "{"
            << "\"meta\":{"
            << "\"probe_type\":\"vp_bypass_zero_perturbation\""
            << ",\"elf_path\":" << json_str(elf_path)
            << ",\"symbols_loaded\":" << (symbols_loaded_ ? "true" : "false")
            << ",\"sim_mhz\":" << json_num(sim_mhz)
            << ",\"period_ns\":" << json_num(period_ns_)
            << ",\"capacity\":" << capacity_
            << ",\"sample_count\":" << samples_.size()
            << ",\"overflow_dropped\":" << overflow_dropped_
            << ",\"fw_ilm_delta_bytes\":0"
            << ",\"fw_dlm_delta_bytes\":0"
            << ",\"fw_stack_delta_bytes\":0"
            << "},"
            << "\"integrity\":{"
            << "\"overflow_dropped\":" << overflow_dropped_
            << ",\"unmatched_rsp_count\":" << unmatched_rsp_count_
            << ",\"missing_pair_count\":" << missing_pair_count_
            << ",\"negative_interval_count\":" << negative_interval_count_
            << ",\"stale_drop_count\":" << stale_drop_count_
            << ",\"late_epoch_count\":" << late_epoch_count_
            << ",\"err_rsp_count\":" << err_rsp_count_
            << ",\"refetch_count\":" << refetch_count_
            << ",\"sync_ul_lookup_count\":" << sync_ul_lookup_count_
            << ",\"unclosed_waiter_count\":" << unclosed_waiter_count_
            << ",\"integrity_ok\":" << (integrity_ok ? "true" : "false")
            << "},"
            << "\"summary\":{"
            << "\"kind_hist\":" << json_hist(kind_hist)
            << ",\"obs_reason_hist\":" << json_hist(obs_reason_hist)
            << ",\"resume_reason_hist\":" << json_hist(resume_reason_hist)
            << ",\"ready_to_observed_us\":" << dist_stats_json(ready_to_obs_all)
            << ",\"ready_to_observed_busy_us\":" << dist_stats_json(ready_to_obs_busy)
            << ",\"ready_to_observed_idle_us\":" << dist_stats_json(ready_to_obs_idle)
            << ",\"observed_to_waiter_ready_us\":" << dist_stats_json(obs_to_wready_all)
            << ",\"waiter_ready_to_resume_us\":" << dist_stats_json(wready_to_resume_all)
            << ",\"ready_to_resume_us\":" << dist_stats_json(ready_to_resume_all)
            << ",\"ready_to_resume_busy_us\":" << dist_stats_json(ready_to_resume_busy)
            << ",\"ready_to_resume_idle_us\":" << dist_stats_json(ready_to_resume_idle)
            << ",\"resume_to_dma2_submit_us\":" << dist_stats_json(resume_to_dma2_all)
            << ",\"resume_to_wire_done_us\":" << dist_stats_json(resume_to_wire_all)
            << "},"
            << "\"samples\":" << samples_ss.str()
            << "}";
        return out.str();
    }

private:
    static double ns_to_us(double ns) { return (ns < 0.0) ? -1.0 : (ns * 1e-3); }

    static bool in_func(uint32_t pc, const ElfSymInfo& sym) {
        return sym.found && pc >= sym.addr && pc < (sym.addr + sym.size);
    }

    uint32_t read_dlm_u32(uint32_t off, uint32_t fallback) const {
        if (off == 0xFFFFFFFFU || off + 4U > dlm_size_) return fallback;
        uint32_t v = 0U;
        std::memcpy(&v, dlm_raw_ + off, 4U);
        return v;
    }

    uint16_t read_dlm_u16(uint32_t off, uint16_t fallback) const {
        if (off == 0xFFFFFFFFU || off + 2U > dlm_size_) return fallback;
        uint16_t v = 0U;
        std::memcpy(&v, dlm_raw_ + off, 2U);
        return v;
    }

    uint8_t read_dlm_u8(uint32_t off, uint8_t fallback) const {
        if (off == 0xFFFFFFFFU || off + 1U > dlm_size_) return fallback;
        return dlm_raw_[off];
    }

    double compute_lock_overlap(double a_ns, double b_ns) const {
        if (b_ns <= a_ns) return 0.0;
        double ov = 0.0;
        for (auto it = lock_intervals_.rbegin(); it != lock_intervals_.rend(); ++it) {
            if (it->second <= a_ns) break;
            const double lo = std::max(a_ns, it->first);
            const double hi = std::min(b_ns, it->second);
            if (hi > lo) ov += (hi - lo);
        }
        if (sched_lock_open_) {
            const double lo = std::max(a_ns, sched_lock_start_ns_);
            if (b_ns > lo) ov += (b_ns - lo);
        }
        return ov;
    }

    static std::string classify_obs_reason(bool active, bool in_trap, uint32_t prio, uint32_t task, bool sched_lock) {
        if (!active) return "idle_wfi_irq_wakeup";
        if (in_trap) return "busy_isr";
        if (prio == N22_PRIO_MED || task == 2U) {
            return sched_lock ? "busy_med_ul_sched_lock" : "busy_med_ul_unlocked";
        }
        if (prio == N22_PRIO_HIGH) {
            if (task == 0U) return "busy_high_reap";
            if (task == 1U) return "busy_high_dl_batch";
            return "busy_high_other";
        }
        if (prio == N22_PRIO_LOW || task == 3U) return "busy_low_diag";
        return "busy_scheduler_loop";
    }

    static std::string classify_resume_reason(const ResumeLatencySample& s) {
        if (s.was_refetch) return "refetch_invalidation";
        if (s.sdio_defer_count > 0U) return "sdio_credit_defer";
        if (s.waiters_ahead_at_ready > 0U || s.is_dedup_waiter) return "same_flow_or_fifo_ahead";
        if (s.observer_task == 0U) return "high_reap_to_high_dl_handoff";
        return "immediate_same_slice";
    }

    void handle_ctx_state_change(uint32_t cid, uint8_t old_st, uint8_t new_st, double ts_ns) {
        const uint32_t ctx_base = kCtxPoolOff + cid * kCtxStride;
        if (old_st == kCtxFree && (new_st == kCtxWaitEntry || new_st == kCtxReady)) {
            /* Newly parked DL miss context */
            const uint32_t fid = read_dlm_u32(ctx_base + kCtxOffFid, 0xFFFFFFFFU);
            const uint32_t bid = read_dlm_u32(ctx_base + kCtxOffBatchId, 0U);
            const uint16_t e_idx = read_dlm_u16(ctx_base + kCtxOffEntryIdx, 0xFFFFU);
            const uint16_t slot  = read_dlm_u16(ctx_base + kCtxOffSlot, 0xFFFFU);
            const uint8_t  eidx  = read_dlm_u8(ctx_base + kCtxOffEslotIdx, 0U);
            const uint32_t eslot_off = (eslot_meta_dlm_off_ != 0xFFFFFFFFU && eidx < kCtxCount)
                ? (eslot_meta_dlm_off_ + eidx * 12U) : 0xFFFFFFFFU;
            const uint32_t cookie = read_dlm_u32(eslot_off != 0xFFFFFFFFU ? (eslot_off + 8U) : 0xFFFFFFFFU, 0U);
            const uint32_t epoch  = read_dlm_u32(cmdq_epoch_dlm_off_, 1U);

            ctx_gen_[cid]++;
            bool is_dedup = false;
            uint32_t waiter_idx = 0U;
            if (eidx < kCtxCount) {
                if (eslot_active_cookie_[eidx] != cookie) {
                    eslot_active_cookie_[eidx] = cookie;
                    eslot_gen_[eidx]++;
                    eslot_waiter_cnt_[eidx] = 1U;
                    eslot_rsp_sample_idx_[eidx] = -1;
                    is_dedup = false;
                    waiter_idx = 0U;
                } else {
                    waiter_idx = eslot_waiter_cnt_[eidx]++;
                    is_dedup = true;
                }
            }

            if (samples_.size() < capacity_) {
                ResumeLatencySample s;
                s.queue_epoch = epoch;
                s.cookie = cookie;
                s.eslot_idx = eidx;
                s.eslot_gen = (eidx < kCtxCount) ? eslot_gen_[eidx] : 0U;
                s.ctx_idx = cid;
                s.ctx_gen = ctx_gen_[cid];
                s.fid = fid;
                s.batch_id = bid;
                s.entry_idx = e_idx;
                s.slot = slot;
                s.dedup_waiter_idx = waiter_idx;
                s.is_dedup_waiter = is_dedup;
                s.sample_kind = is_dedup ? "dedup" : "normal";
                s.t_park_ns = ts_ns;

                bool need_pending_obs = false;
                /* Dedup waiter joining after hardware RSP_READY already fired for this eslot:
                 * Preserve exact hardware RSP_READY and RSP_OBSERVED from primary sample (zero overwrite/backfill). */
                if (is_dedup && eidx < kCtxCount && eslot_rsp_sample_idx_[eidx] >= 0) {
                    const auto& prim = samples_[static_cast<size_t>(eslot_rsp_sample_idx_[eidx])];
                    s.rsp_seq = prim.rsp_seq;
                    s.rsp_prod_after = prim.rsp_prod_after;
                    s.rsp_status = prim.rsp_status;
                    s.rsp_completed_bytes = prim.rsp_completed_bytes;
                    s.t_publish_ns = prim.t_publish_ns;
                    s.t_accept_ns = prim.t_accept_ns;
                    s.t_eng_start_ns = prim.t_eng_start_ns;
                    s.t_eng_done_ns = prim.t_eng_done_ns;
                    s.t_rsp_ready_ns = prim.t_rsp_ready_ns;
                    s.sim_cyc_at_ready = prim.sim_cyc_at_ready;
                    s.iss_cyc_at_ready = prim.iss_cyc_at_ready;
                    s.cpu_state_at_ready = prim.cpu_state_at_ready;
                    s.prio_at_ready = prim.prio_at_ready;
                    s.task_at_ready = prim.task_at_ready;
                    s.sched_lock_at_ready = prim.sched_lock_at_ready;
                    s.irq_armed_at_ready = prim.irq_armed_at_ready;
                    s.in_trap_at_ready = prim.in_trap_at_ready;
                    s.dl_miss_active_at_ready = prim.dl_miss_active_at_ready;
                    s.dl_miss_ready_at_ready = prim.dl_miss_ready_at_ready;
                    s.sdio_wait_pending_at_ready = prim.sdio_wait_pending_at_ready;
                    if (prim.t_rsp_observed_ns >= 0.0) {
                        s.t_rsp_observed_ns = prim.t_rsp_observed_ns;
                        s.sim_cyc_at_observed = prim.sim_cyc_at_observed;
                        s.iss_cyc_at_observed = prim.iss_cyc_at_observed;
                        s.observer_task = prim.observer_task;
                        s.sched_lock_overlap_ns = prim.sched_lock_overlap_ns;
                    } else {
                        need_pending_obs = true;
                    }
                    if (new_st == kCtxReady) {
                        s.t_waiter_ready_ns = ts_ns; /* genuine DLM c->state = READY write timestamp */
                        s.sim_cyc_at_waiter_ready = static_cast<uint64_t>(std::llround(ts_ns / period_ns_));
                        s.wait_reason_obs = "dedup_already_ready";
                    } else {
                        s.wait_reason_obs = "dedup_joined_after_rsp_ready";
                    }
                }

                size_t idx = samples_.size();
                samples_.push_back(std::move(s));
                if (need_pending_obs) pending_obs_indices_.push_back(idx);
                ctx_sample_idx_[cid] = static_cast<int>(idx);
                if (fid != 0xFFFFFFFFU) fid_to_sample_[fid] = idx;
            } else {
                ++overflow_dropped_;
                ctx_sample_idx_[cid] = -1;
            }
        } else if (old_st == kCtxWaitEntry && new_st == kCtxReady) {
            /* WAITER_READY inside cmdq_handle_async_rsp */
            int sidx = ctx_sample_idx_[cid];
            if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                auto& s = samples_[sidx];
                s.t_waiter_ready_ns = ts_ns;
                s.sim_cyc_at_waiter_ready = static_cast<uint64_t>(std::llround(ts_ns / period_ns_));
                s.waiters_ahead_at_ready = read_dlm_u8(miss_ready_dlm_off_, 0U);
            }
        } else if (new_st == kCtxFree && old_st != kCtxFree) {
            /* Context released at end of drain_dl_miss_ready */
            int sidx = ctx_sample_idx_[cid];
            if (sidx >= 0 && static_cast<size_t>(sidx) < samples_.size()) {
                auto& s = samples_[sidx];
                s.t_ctx_release_ns = ts_ns;

            }
            if (active_resume_cid_ == cid) active_resume_cid_ = 0xFFFFFFFFU;
            ctx_sample_idx_[cid] = -1;
        }
    }

    static std::string json_str(const std::string& s) {
        std::ostringstream oss;
        oss << "\"";
        for (unsigned char c : s) {
            if (c == '\"') oss << "\\\"";
            else if (c == '\\') oss << "\\\\";
            else if (c == '\b') oss << "\\b";
            else if (c == '\f') oss << "\\f";
            else if (c == '\n') oss << "\\n";
            else if (c == '\r') oss << "\\r";
            else if (c == '\t') oss << "\\t";
            else if (c < 0x20U) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                oss << buf;
            } else {
                oss << static_cast<char>(c);
            }
        }
        oss << "\"";
        return oss.str();
    }

    static std::string json_num(double v) {
        if (!std::isfinite(v)) return "-1.0";
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(6) << v;
        return oss.str();
    }

    static std::string json_hist(const std::unordered_map<std::string, uint32_t>& m) {
        std::vector<std::string> keys;
        keys.reserve(m.size());
        for (const auto& kv : m) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        std::ostringstream oss;
        oss << "{";
        for (size_t i = 0; i < keys.size(); ++i) {
            if (i > 0) oss << ",";
            oss << json_str(keys[i]) << ":" << m.at(keys[i]);
        }
        oss << "}";
        return oss.str();
    }

    static std::string dist_stats_json(std::vector<double> vals) {
        if (vals.empty()) {
            return "{\"n\":0,\"min\":0.0,\"p50\":0.0,\"p95\":0.0,\"p99\":0.0,\"max\":0.0,\"mean\":0.0}";
        }
        std::sort(vals.begin(), vals.end());
        double sum = 0.0;
        for (double v : vals) sum += v;
        auto pct = [&](double q) -> double {
            const double pos = q * static_cast<double>(vals.size() - 1U);
            const size_t lo = static_cast<size_t>(std::floor(pos));
            const size_t hi = std::min(vals.size() - 1U, lo + 1U);
            const double frac = pos - static_cast<double>(lo);
            return vals[lo] * (1.0 - frac) + vals[hi] * frac;
        };
        std::ostringstream oss;
        oss << "{\"n\":" << vals.size()
            << ",\"min\":" << json_num(vals.front())
            << ",\"p50\":" << json_num(pct(0.50))
            << ",\"p95\":" << json_num(pct(0.95))
            << ",\"p99\":" << json_num(pct(0.99))
            << ",\"max\":" << json_num(vals.back())
            << ",\"mean\":" << json_num(sum / static_cast<double>(vals.size()))
            << "}";
        return oss.str();
    }

    const uint8_t* dlm_raw_ = nullptr;
    uint32_t dlm_size_ = 0;
    double period_ns_ = 5.0;
    uint32_t capacity_ = 65536U;
    bool symbols_loaded_ = false;
    ResumeElfSymbols syms_{};

    uint32_t sched_dlm_off_ = 0xFFFFFFFFU;
    uint32_t sched_cur_task_off_ = 0xFFFFFFFFU;
    uint32_t sched_cur_prio_off_ = 0xFFFFFFFFU;
    uint32_t sched_lock_cnt_off_ = 0xFFFFFFFFU;
    uint32_t sched_ready_mask0_off_ = 0xFFFFFFFFU;
    uint32_t eslot_meta_dlm_off_ = 0xFFFFFFFFU;
    uint32_t cmdq_epoch_dlm_off_ = 0xFFFFFFFFU;
    uint32_t miss_active_dlm_off_ = 0xFFFFFFFFU;
    uint32_t miss_ready_dlm_off_ = 0xFFFFFFFFU;
    uint32_t sdio_wait_head_off_ = 0xFFFFFFFFU;
    uint32_t sdio_wait_tail_off_ = 0xFFFFFFFFU;

    uint32_t last_pc_ = 0;
    bool in_trap_ = false;
    bool irq_armed_ = false;
    double last_isr_enter_ns_ = -1.0;
    double last_isr_exit_ns_ = -1.0;

    bool sched_lock_open_ = false;
    double sched_lock_start_ns_ = 0.0;
    std::vector<std::pair<double, double>> lock_intervals_;

    std::array<uint8_t, kCtxCount> ctx_state_shadow_{};
    std::array<uint32_t, kCtxCount> ctx_gen_{};
    std::array<int, kCtxCount> ctx_sample_idx_{};
    std::array<uint32_t, kCtxCount> eslot_gen_{};
    std::array<uint32_t, kCtxCount> eslot_waiter_cnt_{};
    std::array<uint32_t, kCtxCount> eslot_active_cookie_{};
    std::array<int, kCtxCount> eslot_rsp_sample_idx_{};
    uint32_t active_resume_cid_ = 0xFFFFFFFFU;

    std::vector<ResumeLatencySample> samples_;
    std::vector<size_t> pending_obs_indices_;
    std::unordered_map<uint32_t, size_t> fid_to_sample_;

    uint64_t overflow_dropped_ = 0;
    uint64_t unmatched_rsp_count_ = 0;
    uint64_t missing_pair_count_ = 0;
    uint64_t negative_interval_count_ = 0;
    uint64_t stale_drop_count_ = 0;
    uint64_t late_epoch_count_ = 0;
    uint64_t err_rsp_count_ = 0;
    uint64_t refetch_count_ = 0;
    uint64_t sync_ul_lookup_count_ = 0;
    uint64_t unclosed_waiter_count_ = 0;
};

}  // namespace u380
