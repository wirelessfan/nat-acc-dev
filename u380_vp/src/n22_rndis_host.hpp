#pragma once
/**
 * @file n22_rndis_host.hpp
 * @brief V0.9.5.1 VP++ Host Harness for Real N22 RNDIS Aggregate Replay ('RND1').
 *
 * Included by n22_vp.cpp so it shares N22LocalBus, InstructionPort, and exact
 * trap-entry..MRET ISR accounting without touching V0.9.3/V0.9.4 'BID3'.
 */

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "n22_rndis_abi.h"
#include "models/cellular_dtd_tlm.hpp"

namespace u380 {

static std::vector<uint8_t> hex_to_bytes(const std::string& hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        auto nibble = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return uint8_t(c - '0');
            if (c >= 'a' && c <= 'f') return uint8_t(10 + c - 'a');
            if (c >= 'A' && c <= 'F') return uint8_t(10 + c - 'A');
            return 0U;
        };
        out.push_back(uint8_t((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    }
    return out;
}

static std::string bytes_to_hex(const uint8_t* data, size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        s.push_back(kHex[data[i] >> 4]);
        s.push_back(kHex[data[i] & 0x0FU]);
    }
    return s;
}

static uint32_t rnd1_hash_feed(uint32_t h, uint32_t val, uint32_t nbytes) {
    for (int i = int(nbytes) - 1; i >= 0; --i) {
        h = (h ^ ((val >> (8 * i)) & 0xFFU)) * 16777619U;
    }
    return h;
}

static uint32_t rnd1_hash_tuple(uint32_t lan_ip, uint32_t rem_ip, uint16_t lan_port,
                                uint16_t rem_port, uint8_t proto, uint32_t seed) {
    uint32_t h = seed;
    h = rnd1_hash_feed(h, lan_ip, 4U);
    h = rnd1_hash_feed(h, rem_ip, 4U);
    h = rnd1_hash_feed(h, lan_port, 2U);
    h = rnd1_hash_feed(h, rem_port, 2U);
    h = rnd1_hash_feed(h, proto, 1U);
    return h ^ (h >> 16);
}

struct RndisUlAggInput {
    uint32_t batch_id = 0;
    double   arrival_us = 0.0;
    uint32_t first_frame_id = 0;
    uint32_t expected_frames = 0;
    bool     has_expected_frames = false;
    uint32_t now_tick = 1;
    std::vector<uint8_t> wire_bytes;
    std::vector<double>  frame_arrivals_us;
};

struct RndisDlBatchInput {
    uint32_t batch_id = 0;
    double   arrival_us = 0.0;
    uint32_t first_frame_id = 0;
    uint32_t now_tick = 1;
    std::vector<std::vector<uint8_t>> l3_packets;
    std::vector<double>               frame_arrivals_us;
};

struct RndisScenario {
    uint32_t wan_ip = 0xCB00710AU; /* 203.0.113.10 */
    uint32_t dtd_depth = 2U;
    double   dtd_us = 3.0;
    uint32_t usb_term_policy = 1U;
    uint32_t inject_dma2_err_frame = 0xFFFFFFFFU;
    uint32_t inject_dma2_err_mode = 0U;
    bool     coalesce_dtd_irq = true;
    std::vector<RndisUlAggInput>   ul_aggs;
    std::vector<RndisDlBatchInput> dl_batches;
    uint32_t total_expected_ul_frames = 0;
    uint32_t total_expected_dl_frames = 0;
    nlohmann::json raw;
};

static RndisScenario load_rndis_scenario(const std::string& path, SimpleMemTlm& sram, HyperRamTlm& hyperram) {
    std::ifstream ifs(path);
    if (!ifs) throw std::runtime_error("Cannot open RNDIS scenario: " + path);
    nlohmann::json j;
    ifs >> j;

    RndisScenario sc;
    sc.raw = j;
    sc.wan_ip = j.value("wan_ip", 0xCB00710AU);
    sc.dtd_depth = j.value("dtd_depth", 2U);
    sc.dtd_us = j.value("dtd_us", 3.0);
    sc.usb_term_policy = j.value("usb_term_policy", 1U);
    sc.inject_dma2_err_frame = j.value("inject_dma2_err_frame", 0xFFFFFFFFU);
    sc.inject_dma2_err_mode = j.value("inject_dma2_err_mode", 0U);
    sc.coalesce_dtd_irq = j.value("coalesce_dtd_irq", true);

    /* Clear SRAM tables & HyperRAM hot table */
    std::memset(sram.raw_ptr(), 0, sram.size());
    std::memset(hyperram.raw_ptr(), 0, DDR_NAT_HOT_SIZE);

    /* 1. Seed Client Table @ SRAM_CLIENT_OFFSET */
    auto* clients = reinterpret_cast<nat_client_entry_t*>(sram.raw_ptr() + SRAM_CLIENT_OFFSET);
    if (j.contains("clients")) {
        for (const auto& c : j["clients"]) {
            uint32_t idx = c.value("idx", 0U) & 0x0FU;
            clients[idx].lan_ip     = c.value("lan_ip", 0U);
            clients[idx].client_gen = uint8_t(c.value("client_gen", 1U));
            clients[idx].flags      = uint8_t(c.value("flags", 1U));
            clients[idx].dst_port   = uint8_t(c.value("dst_port", uint32_t(DP_PORT_USB_RNDIS)));
            auto mac = hex_to_bytes(c.value("lan_mac", std::string("020000000010")));
            for (size_t k = 0; k < 6 && k < mac.size(); ++k) clients[idx].lan_mac[k] = mac[k];
        }
    }

    /* 2. Seed Static Rules @ SRAM_STATIC_OFFSET */
    auto* srules = reinterpret_cast<nat_static_rule_t*>(sram.raw_ptr() + SRAM_STATIC_OFFSET);
    if (j.contains("static_rules")) {
        uint32_t si = 0;
        for (const auto& r : j["static_rules"]) {
            if (si >= NAT_MAX_STATIC_RULES) break;
            srules[si].wan_port   = uint16_t(r.value("wan_port", 0U));
            srules[si].lan_port   = uint16_t(r.value("lan_port", 0U));
            srules[si].proto      = uint8_t(r.value("proto", uint32_t(NAT_PROTO_TCP)));
            srules[si].client_idx = uint8_t(r.value("client_idx", 0U));
            srules[si].flags      = uint8_t(r.value("flags", 1U));
            srules[si].client_gen = 0U;
            ++si;
        }
    }

    /* 3. Seed NAT Hot Table (HyperRAM) + UL 2-Choice Hash Index (SRAM) */
    auto* hot = reinterpret_cast<nat_hot_entry_t*>(hyperram.raw_ptr());
    auto* ul_idx = reinterpret_cast<ul_hash_bucket_t*>(sram.raw_ptr() + SRAM_UL_IDX_OFFSET);
    if (j.contains("flows")) {
        for (const auto& f : j["flows"]) {
            uint16_t idx       = uint16_t(f.value("idx", 0U));
            uint8_t  proto     = uint8_t(f.value("proto", uint32_t(NAT_PROTO_TCP)));
            uint8_t  cidx      = uint8_t(f.value("client_idx", 0U));
            uint8_t  cgen      = uint8_t(f.value("client_gen", 1U));
            uint8_t  pgen      = uint8_t(f.value("port_gen", 0U));
            uint32_t lan_ip    = f.value("lan_ip", 0U);
            uint32_t rem_ip    = f.value("remote_ip", 0U);
            uint16_t lan_port  = uint16_t(f.value("lan_port", 0U));
            uint16_t rem_port  = uint16_t(f.value("remote_port", 0U));

            uint32_t h1 = rnd1_hash_tuple(lan_ip, rem_ip, lan_port, rem_port, proto, 2166136261U);
            uint32_t h2 = rnd1_hash_tuple(lan_ip, rem_ip, lan_port, rem_port, proto, 0x9E3779B9U);
            uint32_t b1 = h1 & 0xFFFU;
            uint32_t b2 = h2 & 0xFFFU;
            uint16_t tag16 = uint16_t((h1 >> 16) ^ (h1 & 0xFFFFU));

            hot[idx].flags       = uint8_t(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (proto << NAT_FLAG_PROTO_SHIFT));
            hot[idx].client_idx  = cidx;
            hot[idx].client_gen  = cgen;
            hot[idx].port_gen    = pgen;
            hot[idx].lan_port    = lan_port;
            hot[idx].remote_port = rem_port;
            hot[idx].remote_ip   = rem_ip;
            hot[idx].ul_hash_key = h1;
            hot[idx].next_idx    = 0xFFFFU;

            bool placed = false;
            for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS && !placed; ++w) {
                if (!nat_ul_slot_is_valid(ul_idx[b1].way[w])) {
                    ul_idx[b1].way[w] = nat_ul_slot_pack(tag16, idx, UL_SLOT_FLAG_VALID);
                    placed = true;
                }
            }
            for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS && !placed; ++w) {
                if (!nat_ul_slot_is_valid(ul_idx[b2].way[w])) {
                    ul_idx[b2].way[w] = nat_ul_slot_pack(tag16, idx, UL_SLOT_FLAG_VALID);
                    placed = true;
                }
            }
            if (!placed) {
                uint16_t head = nat_ul_slot_idx(ul_idx[b1].way[0]);
                hot[idx].next_idx = head;
                ul_idx[b1].way[0] = nat_ul_slot_pack(tag16, idx, UL_SLOT_FLAG_VALID | UL_SLOT_FLAG_OVERFLOW);
            }
        }
    }

    /* 4. Load UL RNDIS Aggregates */
    if (j.contains("ul_aggregates")) {
        for (const auto& a : j["ul_aggregates"]) {
            RndisUlAggInput u;
            u.batch_id        = a.value("batch_id", 0U);
            u.arrival_us      = a.value("arrival_us", 0.0);
            u.first_frame_id      = a.value("first_frame_id", 0U);
            u.has_expected_frames = a.contains("expected_frames");
            u.expected_frames     = a.value("expected_frames", 0U);
            u.now_tick            = a.value("now_tick", 1U);
            u.wire_bytes          = hex_to_bytes(a.value("wire_hex", std::string("")));
            if (a.contains("frame_arrivals_us")) {
                for (const auto& t : a["frame_arrivals_us"]) {
                    u.frame_arrivals_us.push_back(t.get<double>());
                }
            }
            sc.total_expected_ul_frames += u.expected_frames;
            sc.ul_aggs.push_back(std::move(u));
        }
    }

    /* 5. Load DL Batches */
    if (j.contains("dl_batches")) {
        for (const auto& d : j["dl_batches"]) {
            RndisDlBatchInput b;
            b.batch_id       = d.value("batch_id", 0U);
            b.arrival_us     = d.value("arrival_us", 0.0);
            b.first_frame_id = d.value("first_frame_id", 0U);
            b.now_tick       = d.value("now_tick", 1U);
            for (const auto& h : d["l3_hex"]) {
                b.l3_packets.push_back(hex_to_bytes(h.get<std::string>()));
            }
            if (d.contains("frame_arrivals_us")) {
                for (const auto& t : d["frame_arrivals_us"]) {
                    b.frame_arrivals_us.push_back(t.get<double>());
                }
            }
            sc.total_expected_dl_frames += uint32_t(b.l3_packets.size());
            sc.dl_batches.push_back(std::move(b));
        }
    }

    return sc;
}

namespace {
class FwRndisReplayHost : public sc_core::sc_module {
public:
    SimpleMemTlm& dlm;
    HyperRamTlm&  hyperram;
    RndisScenario& sc;
    N22TimingCounters& stats;
    const double period_ns;
    rv32::ISS& cpu;
    const std::string irq_mode;
    const double tick_us;
    const uint32_t bg_cycles;
    RndisDtdHook& dtd_hook;

    sc_core::sc_time epoch;
    bool boot_done = false;
    bool abi_ok = false;
    bool sim_done = false;
    bool owner_err = false;
    sc_core::sc_event fw_booted_ev;
    sc_core::sc_event owner_free_ev;

    /* Owner pool tracking on Host side */
    std::array<bool, RND1_AGG_OWNER_COUNT> owner_in_use{};
    std::array<uint32_t, RND1_AGG_OWNER_COUNT> owner_gen{};
    uint32_t free_owners = RND1_AGG_OWNER_COUNT;
    uint32_t min_free_owners = RND1_AGG_OWNER_COUNT;
    uint32_t owners_released_count = 0;

    /* Exact 5-phase + ISR telemetry */
    enum class Phase { IDLE, UNWRAP, NAT, ENCAP, DMA, SCHED, ISR };
    bool is_active = false;
    Phase phase = Phase::IDLE;
    Phase saved_phase = Phase::IDLE;
    bool isr_woke_from_idle = false;
    sc_core::sc_time phase_ts;
    sc_core::sc_time active_enter_ts;
    bool have_first_active = false;
    double first_active_us = 0.0;
    double last_active_exit_us = 0.0;
    double last_comp_us = 0.0;

    double total_active_ns = 0.0;
    double unwrap_ns = 0.0;
    double nat_ns    = 0.0;
    double encap_ns  = 0.0;
    double dma_ns    = 0.0;
    double sched_ns  = 0.0;
    double isr_ns    = 0.0;
    uint64_t isr_enter_mcycle = 0;
    uint64_t total_isr_mcycle = 0;

    /* Captured outputs for byte-level Python verification */
    std::vector<nlohmann::json> frame_completions;
    std::vector<nlohmann::json> owner_releases;
    std::vector<nlohmann::json> tx_completions;
    std::map<uint32_t, std::string> dtd_l3_hex_by_frame;

    uint32_t ul_frames_done = 0;
    uint32_t dl_frames_done = 0;
    uint32_t ul_fwd_frames = 0;
    uint32_t dl_fwd_frames = 0;
    uint64_t ul_wire_bytes_total = 0;
    uint64_t ul_l3_bytes_total = 0;      /* strictly DTD-forwarded UL L3 bytes */
    uint64_t dl_in_l3_bytes_total = 0;   /* raw DL input L3 bytes */
    uint64_t dl_l3_bytes_total = 0;      /* strictly TX-forwarded DL L3 bytes */
    uint64_t dl_wire_bytes_total = 0;
    uint64_t dma1_kicks_total = 0;
    uint32_t sw_cache_hits = 0;
    uint32_t sw_cache_lookups = 0;

    /* Buffer occupancy, backpressure & wait telemetry (Patch 1) */
    uint32_t peak_ul_owners = 0;
    uint32_t peak_dl_slots = 0;
    uint32_t ul_backpressure_count = 0;
    uint32_t dl_backpressure_count = 0;
    double   ul_owner_wait_us = 0.0;
    double   dl_slot_wait_us = 0.0;
    uint32_t max_tx_agg_bytes = 0;

    /* Per-frame latency tracking (batch-arrival proc + original-arrival E2E) */
    std::map<uint32_t, double> frame_arrival_us;
    std::map<uint32_t, double> frame_orig_arrival_us;
    std::map<uint32_t, uint32_t> dl_frame_tx_req;
    std::map<uint32_t, std::pair<uint64_t, uint32_t>> pending_dl_tx_stats;
    std::vector<double> ul_lat_us;
    std::vector<double> dl_lat_us;
    std::vector<double> ul_e2e_lat_us;
    std::vector<double> dl_e2e_lat_us;
    std::vector<double> agg_wait_us;
    /* Per-(owner_id, generation) UL frame count verification (Patch 2 P1-3) */
    std::map<std::pair<uint32_t, uint32_t>, std::pair<bool, uint32_t>> owner_expected_frames;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner_parsed_frames;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner_comp_count;
    bool buf_overflow_err = false;

    SC_HAS_PROCESS(FwRndisReplayHost);

    FwRndisReplayHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref,
                      HyperRamTlm& hyperram_ref, RndisScenario& sc_ref,
                      N22TimingCounters& counters, double cyc_ns,
                      rv32::ISS& cpu_ref, std::string irq_m, double t_us,
                      uint32_t bg_c, RndisDtdHook& hook_ref)
        : sc_core::sc_module(name), dlm(dlm_ref), hyperram(hyperram_ref), sc(sc_ref),
          stats(counters), period_ns(cyc_ns), cpu(cpu_ref), irq_mode(std::move(irq_m)),
          tick_us(t_us), bg_cycles(bg_c), dtd_hook(hook_ref) {
        owner_in_use.fill(false);
        owner_gen.fill(0U);
        SC_THREAD(boot_thread);
        SC_THREAD(ul_feeder_thread);
        SC_THREAD(dl_feeder_thread);
        SC_THREAD(reaper_thread);
        if (tick_us > 0.0 && irq_mode == "irq") {
            SC_THREAD(tick_irq_thread);
        }
    }

    void trigger_mei_doorbell() {
        if (irq_mode != "poll") {
            cpu.trigger_external_interrupt(MachineMode);
        }
    }

    void flush_phase(sc_core::sc_time ts) {
        if (!is_active || phase == Phase::IDLE) return;
        const double dt_ns = (ts > phase_ts) ? (ts - phase_ts).to_seconds() * 1e9 : 0.0;
        if (phase == Phase::UNWRAP)     unwrap_ns += dt_ns;
        else if (phase == Phase::NAT)   nat_ns    += dt_ns;
        else if (phase == Phase::ENCAP) encap_ns  += dt_ns;
        else if (phase == Phase::DMA)   dma_ns    += dt_ns;
        else if (phase == Phase::SCHED) sched_ns  += dt_ns;
        else if (phase == Phase::ISR)   isr_ns    += dt_ns;
        phase_ts = ts;
    }

    void handle_active_flag(uint32_t flag, sc_core::sc_time ts) {
        if (!boot_done) return;
        if (flag != 0U && !is_active) {
            is_active = true;
            active_enter_ts = ts;
            phase = Phase::SCHED;
            phase_ts = ts;
            if (!have_first_active) {
                have_first_active = true;
                first_active_us = ts.to_seconds() * 1e6;
            }
        } else if (flag == 0U && is_active) {
            flush_phase(ts);
            total_active_ns += (ts > active_enter_ts) ? (ts - active_enter_ts).to_seconds() * 1e9 : 0.0;
            last_active_exit_us = ts.to_seconds() * 1e6;
            is_active = false;
            phase = Phase::IDLE;
        }
    }

    void handle_phase_hook(uint32_t val, sc_core::sc_time ts) {
        if (!boot_done || !is_active) return;
        flush_phase(ts);
        if (val == RND1_PHASE_UNWRAP)     phase = Phase::UNWRAP;
        else if (val == RND1_PHASE_NAT)   phase = Phase::NAT;
        else if (val == RND1_PHASE_ENCAP) phase = Phase::ENCAP;
        else if (val == RND1_PHASE_DMA)   phase = Phase::DMA;
        else                              phase = Phase::SCHED;
    }

    uint32_t host_trap_depth = 0;

    void handle_trap_enter(sc_core::sc_time ts) {
        if (!boot_done) return;
        if (host_trap_depth++ > 0U) return;
        isr_enter_mcycle = cpu._compute_and_get_current_cycles();
        if (!is_active) {
            isr_woke_from_idle = true;
            handle_active_flag(1U, ts);
            saved_phase = Phase::IDLE;
        } else {
            isr_woke_from_idle = false;
            flush_phase(ts);
            saved_phase = phase;
        }
        phase = Phase::ISR;
        phase_ts = ts;
    }

    void handle_trap_exit(sc_core::sc_time ts) {
        if (!boot_done) return;
        if (host_trap_depth == 0U || --host_trap_depth > 0U) return;
        const uint64_t now_cyc = cpu._compute_and_get_current_cycles();
        if (now_cyc >= isr_enter_mcycle) total_isr_mcycle += (now_cyc - isr_enter_mcycle);
        if (is_active) flush_phase(ts);
        if (isr_woke_from_idle) {
            isr_woke_from_idle = false;
            handle_active_flag(0U, ts);
        } else if (is_active) {
            phase = saved_phase;
            phase_ts = ts;
        }
    }

    void on_dtd_retired(uint32_t pkt_idx, const std::vector<uint8_t>& l3) {
        dtd_l3_hex_by_frame[pkt_idx] = bytes_to_hex(l3.data(), l3.size());
        ul_l3_bytes_total += l3.size();
        ++ul_fwd_frames;
        const double now_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
        auto it = frame_arrival_us.find(pkt_idx);
        if (it != frame_arrival_us.end()) {
            ul_lat_us.push_back(std::max(0.0, now_us - it->second));
        }
        auto oit = frame_orig_arrival_us.find(pkt_idx);
        if (oit != frame_orig_arrival_us.end()) {
            ul_e2e_lat_us.push_back(std::max(0.0, now_us - oit->second));
        }
        /* Wake N22 on DTD retire: always in per-packet IRQ mode, or only when N22 is idle/stalled in batch mode */
        if (irq_mode != "poll") {
            if (!sc.coalesce_dtd_irq || !is_active) {
                cpu.trigger_external_interrupt(MachineMode);
            }
        }
    }

    void boot_thread() {
        auto* ctrl = reinterpret_cast<volatile n22_rndis_ctrl_t*>(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET);
        std::memset(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET, 0, sizeof(n22_rndis_ctrl_t));
        ctrl->wan_ip                = sc.wan_ip;
        ctrl->dtd_depth             = sc.dtd_depth;
        ctrl->static_rule_count     = sc.raw.contains("static_rules") ? uint32_t(sc.raw["static_rules"].size()) : 0U;
        ctrl->static_rule_gen       = 1U;
        ctrl->irq_ctrl_flags        = (irq_mode == "irq") ? 2U : ((irq_mode == "wfi") ? 1U : 0U);
        ctrl->bg_work_cycles        = bg_cycles;
        ctrl->usb_term_policy       = sc.usb_term_policy;
        ctrl->inject_dma2_err_frame = sc.inject_dma2_err_frame;
        ctrl->inject_dma2_err_mode  = sc.inject_dma2_err_mode;

        for (uint32_t i = 0; i < RND1_AGG_OWNER_COUNT; ++i) {
            ctrl->owners[i].owner_id   = i;
            ctrl->owners[i].generation = 0U;
            ctrl->owners[i].base_addr  = RND1_RX_AGG_POOL_BASE + i * RND1_AGG_SLOT_BYTES;
            ctrl->owners[i].capacity   = RND1_AGG_SLOT_BYTES;
            ctrl->owners[i].state      = UNI_OWNER_FREE;
            ctrl->owners[i].err_offset = 0xFFFFFFFFU;
        }

        dtd_hook.chain_us    = sc.dtd_us;
        dtd_hook.depth       = sc.dtd_depth;
        dtd_hook.pkt_idx_ptr = &ctrl->dtd_doorbell_pkt_idx;
        dtd_hook.retired_ptr = &ctrl->dtd_retired_cnt;
        dtd_hook.on_retired  = [this](uint32_t fid, const std::vector<uint8_t>& l3) {
            this->on_dtd_retired(fid, l3);
        };

        while (ctrl->fw_ready != FW_RNDIS_READY_MAGIC) {
            wait(1.0, sc_core::SC_US);
            if (sc_core::sc_time_stamp().to_seconds() * 1e6 > 2000.0) {
                std::cerr << "[VP++ RNDIS] Timeout waiting for RND1 fw_ready\n";
                sc_core::sc_stop();
                return;
            }
        }
        abi_ok = true;
        boot_done = true;
        epoch = sc_core::sc_time_stamp();
        fw_booted_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void ul_feeder_thread() {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_rndis_ctrl_t*>(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET);

        for (const auto& agg : sc.ul_aggs) {
            sc_core::sc_time target = epoch + sc_core::sc_time(agg.arrival_us, sc_core::SC_US);
            if (target > sc_core::sc_time_stamp()) wait(target - sc_core::sc_time_stamp());

            if (agg.wire_bytes.size() > RND1_AGG_SLOT_BYTES) {
                buf_overflow_err = true;
                std::cerr << "[VP++ RNDIS] ERROR: UL aggregate " << agg.wire_bytes.size()
                          << " B exceeds 16 KiB owner slot\n";
                return;
            }

            /* Acquire free Type-B owner slot */
            uint32_t oid = 0xFFFFFFFFU;
            bool waited_ul = false;
            const sc_core::sc_time w_start = sc_core::sc_time_stamp();
            while (oid == 0xFFFFFFFFU) {
                for (uint32_t i = 0; i < RND1_AGG_OWNER_COUNT; ++i) {
                    if (!owner_in_use[i] &&
                        (uint32_t)(ctrl->ul_agg_prod - ctrl->ul_agg_cons) < RND1_AGG_OWNER_COUNT) {
                        oid = i;
                        break;
                    }
                }
                if (oid == 0xFFFFFFFFU) {
                    if (!waited_ul) { ++ul_backpressure_count; waited_ul = true; }
                    wait(owner_free_ev);
                }
            }
            if (waited_ul) {
                ul_owner_wait_us += (sc_core::sc_time_stamp() - w_start).to_seconds() * 1e6;
            }

            owner_in_use[oid] = true;
            owner_gen[oid] += 1U;
            --free_owners;
            if (free_owners < min_free_owners) min_free_owners = free_owners;
            const uint32_t used_owners = RND1_AGG_OWNER_COUNT - free_owners;
            if (used_owners > peak_ul_owners) peak_ul_owners = used_owners;
            owner_expected_frames[{oid, owner_gen[oid]}] = {agg.has_expected_frames, agg.expected_frames};
            const size_t n_arr = std::max<size_t>(agg.expected_frames, agg.frame_arrivals_us.size());
            for (size_t fi = 0; fi < n_arr; ++fi) {
                const uint32_t fid_i = agg.first_frame_id + uint32_t(fi);
                frame_arrival_us[fid_i] = agg.arrival_us;
                const double orig_t = (fi < agg.frame_arrivals_us.size()) ? agg.frame_arrivals_us[fi] : agg.arrival_us;
                frame_orig_arrival_us[fid_i] = orig_t;
                agg_wait_us.push_back(std::max(0.0, agg.arrival_us - orig_t));
            }

            /* Write raw RNDIS RX aggregate bytes directly into HyperRAM Type-B buffer */
            const uint32_t base = RND1_RX_AGG_POOL_BASE + oid * RND1_AGG_SLOT_BYTES;
            std::memcpy(hyperram.raw_ptr() + (base - HYPERRAM_BASE),
                        agg.wire_bytes.data(), agg.wire_bytes.size());
            ul_wire_bytes_total += agg.wire_bytes.size();

            ctrl->owners[oid].generation    = owner_gen[oid];
            ctrl->owners[oid].valid_bytes   = uint32_t(agg.wire_bytes.size());
            ctrl->owners[oid].rx_time_us    = uint32_t(sc_core::sc_time_stamp().to_seconds() * 1e6);
            ctrl->owners[oid].refs          = 1U; /* parse reference */
            ctrl->owners[oid].state         = UNI_OWNER_ACTIVE;
            ctrl->owners[oid].frames_parsed = 0U;
            ctrl->owners[oid].err_offset    = 0xFFFFFFFFU;

            uint32_t uidx = ctrl->ul_agg_prod & RND1_AGG_OWNER_MASK;
            ctrl->ul_agg_ring[uidx].owner_id       = oid;
            ctrl->ul_agg_ring[uidx].generation     = owner_gen[oid];
            ctrl->ul_agg_ring[uidx].valid_bytes    = uint32_t(agg.wire_bytes.size());
            ctrl->ul_agg_ring[uidx].first_frame_id = agg.first_frame_id;
            ctrl->ul_agg_ring[uidx].arrival_us_lo  = uint32_t(agg.arrival_us);
            ctrl->ul_agg_ring[uidx].now_tick       = agg.now_tick;
            ctrl->ul_agg_ring[uidx].batch_id       = agg.batch_id;
            ctrl->ul_agg_prod = ctrl->ul_agg_prod + 1U;

            trigger_mei_doorbell();
        }
    }

    void dl_feeder_thread() {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_rndis_ctrl_t*>(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET);
        uint32_t slot_cursor = 0U;

        for (const auto& batch : sc.dl_batches) {
            sc_core::sc_time target = epoch + sc_core::sc_time(batch.arrival_us, sc_core::SC_US);
            if (target > sc_core::sc_time_stamp()) wait(target - sc_core::sc_time_stamp());

            const uint32_t need_slots = uint32_t(batch.l3_packets.size());
            if (need_slots > RND1_DL_SLOT_COUNT) {
                buf_overflow_err = true;
                std::cerr << "[VP++ RNDIS] ERROR: DL batch frames " << need_slots
                          << " exceeds RND1_DL_SLOT_COUNT (" << RND1_DL_SLOT_COUNT << ")\n";
                return;
            }
            bool waited_dl = false;
            const sc_core::sc_time dl_w_start = sc_core::sc_time_stamp();
            while ((uint32_t)(ctrl->dl_batch_prod - ctrl->dl_batch_cons) >= RND1_DL_BATCH_RING_SIZE ||
                   ((uint32_t)(slot_cursor - ctrl->fw_dl_frames_consumed) + need_slots) > RND1_DL_SLOT_COUNT) {
                if (!waited_dl) { ++dl_backpressure_count; waited_dl = true; }
                wait(0.2, sc_core::SC_US);
            }
            if (waited_dl) {
                dl_slot_wait_us += (sc_core::sc_time_stamp() - dl_w_start).to_seconds() * 1e6;
            }

            uint32_t first_slot = slot_cursor & RND1_DL_SLOT_MASK;
            uint32_t fi = 0U;
            for (const auto& l3 : batch.l3_packets) {
                if (l3.size() > RND1_DL_SLOT_BYTES) {
                    buf_overflow_err = true;
                    return;
                }
                uint32_t slot = slot_cursor & RND1_DL_SLOT_MASK;
                uint32_t addr = RND1_DL_RX_POOL_BASE + slot * RND1_DL_SLOT_BYTES;
                std::memcpy(hyperram.raw_ptr() + (addr - HYPERRAM_BASE), l3.data(), l3.size());
                ctrl->dl_slot_lens[slot] = uint16_t(l3.size());
                dl_in_l3_bytes_total += l3.size();
                const uint32_t fid_i = batch.first_frame_id + fi;
                frame_arrival_us[fid_i] = batch.arrival_us;
                const double orig_t = (fi < batch.frame_arrivals_us.size()) ? batch.frame_arrivals_us[fi] : batch.arrival_us;
                frame_orig_arrival_us[fid_i] = orig_t;
                agg_wait_us.push_back(std::max(0.0, batch.arrival_us - orig_t));
                ++slot_cursor;
                ++fi;
            }
            const uint32_t used_dl = (uint32_t)(slot_cursor - ctrl->fw_dl_frames_consumed);
            if (used_dl > peak_dl_slots) peak_dl_slots = used_dl;

            uint32_t bidx = ctrl->dl_batch_prod & RND1_DL_BATCH_RING_MASK;
            ctrl->dl_batch_ring[bidx].first_slot     = first_slot;
            ctrl->dl_batch_ring[bidx].frame_count    = uint32_t(batch.l3_packets.size());
            ctrl->dl_batch_ring[bidx].first_frame_id = batch.first_frame_id;
            ctrl->dl_batch_ring[bidx].arrival_us_lo  = uint32_t(batch.arrival_us);
            ctrl->dl_batch_ring[bidx].now_tick       = batch.now_tick;
            ctrl->dl_batch_ring[bidx].batch_id       = batch.batch_id;
            ctrl->dl_batch_prod = ctrl->dl_batch_prod + 1U;

            trigger_mei_doorbell();
        }
    }

    void tick_irq_thread() {
        wait(fw_booted_ev);
        while (!sim_done) {
            wait(tick_us, sc_core::SC_US);
            if (!sim_done) cpu.trigger_timer_interrupt();
        }
    }

    void reaper_thread() {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_rndis_ctrl_t*>(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET);

        const uint32_t target_owners = uint32_t(sc.ul_aggs.size());
        const uint32_t target_dl_batches = uint32_t(sc.dl_batches.size());

        while (true) {
            bool progress = false;

            /* 1. Reap per-frame completions */
            while (ctrl->comp_cons != ctrl->comp_prod) {
                uint32_t cidx = ctrl->comp_cons & RND1_COMP_RING_MASK;
                nlohmann::json fc = {
                    {"frame_id",    uint32_t(ctrl->comp_ring[cidx].frame_id)},
                    {"owner_id",    uint32_t(ctrl->comp_ring[cidx].owner_id)},
                    {"generation",  uint32_t(ctrl->comp_ring[cidx].generation)},
                    {"is_dl",       uint32_t(ctrl->comp_ring[cidx].is_dl)},
                    {"action_code", uint32_t(ctrl->comp_ring[cidx].action_code)},
                    {"out_len",     uint32_t(ctrl->comp_ring[cidx].out_len)},
                    {"ddr_addr",    uint32_t(ctrl->comp_ring[cidx].ddr_addr)},
                    {"dma1_kicks",  uint32_t(ctrl->comp_ring[cidx].dma1_kicks)},
                    {"tx_req_id",   uint32_t(ctrl->comp_ring[cidx].tx_req_id)}
                };
                const uint32_t c_fid  = uint32_t(ctrl->comp_ring[cidx].frame_id);
                const uint32_t c_oid  = uint32_t(ctrl->comp_ring[cidx].owner_id);
                const uint32_t c_gen  = uint32_t(ctrl->comp_ring[cidx].generation);
                const uint32_t c_isdl = uint32_t(ctrl->comp_ring[cidx].is_dl);
                const uint32_t c_act  = uint32_t(ctrl->comp_ring[cidx].action_code);
                const uint32_t c_olen = uint32_t(ctrl->comp_ring[cidx].out_len);
                const uint32_t c_dma1 = uint32_t(ctrl->comp_ring[cidx].dma1_kicks);
                const uint32_t c_req  = uint32_t(ctrl->comp_ring[cidx].tx_req_id);
                dma1_kicks_total += c_dma1;
                if (c_act == RND1_ACT_CACHE_HIT || c_act == RND1_ACT_DL_CACHE_HIT ||
                    c_act == RND1_ACT_OVERFLOW_CACHE_HIT) {
                    ++sw_cache_hits;
                    ++sw_cache_lookups;
                } else if (c_act == RND1_ACT_DMA_HIT || c_act == RND1_ACT_DL_DMA_HIT ||
                           c_act == RND1_ACT_OVERFLOW_DMA_HIT) {
                    ++sw_cache_lookups;
                }
                if (c_isdl) {
                    ++dl_frames_done;
                    const bool dl_fwd = (c_req != 0xFFFFFFFFU) &&
                                        (c_act == RND1_ACT_DL_DMA_HIT ||
                                         c_act == RND1_ACT_DL_CACHE_HIT ||
                                         c_act == RND1_ACT_DL_STATIC_HIT);
                    if (dl_fwd) {
                        auto& st = pending_dl_tx_stats[c_req];
                        st.first += c_olen;
                        st.second += 1U;
                        dl_frame_tx_req[c_fid] = c_req;
                    } else {
                        const double now_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
                        auto it = frame_arrival_us.find(c_fid);
                        if (it != frame_arrival_us.end()) {
                            dl_lat_us.push_back(std::max(0.0, now_us - it->second));
                        }
                        auto oit = frame_orig_arrival_us.find(c_fid);
                        if (oit != frame_orig_arrival_us.end()) {
                            dl_e2e_lat_us.push_back(std::max(0.0, now_us - oit->second));
                        }
                    }
                } else {
                    ++ul_frames_done;
                    owner_comp_count[{c_oid, c_gen}] += 1U;
                    const bool ul_fwd = (c_act == RND1_ACT_DMA_HIT || c_act == RND1_ACT_CACHE_HIT ||
                                         c_act == RND1_ACT_OVERFLOW_DMA_HIT || c_act == RND1_ACT_OVERFLOW_CACHE_HIT);
                    if (!ul_fwd) {
                        const double now_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
                        auto it = frame_arrival_us.find(c_fid);
                        if (it != frame_arrival_us.end()) {
                            ul_lat_us.push_back(std::max(0.0, now_us - it->second));
                        }
                        auto oit = frame_orig_arrival_us.find(c_fid);
                        if (oit != frame_orig_arrival_us.end()) {
                            ul_e2e_lat_us.push_back(std::max(0.0, now_us - oit->second));
                        }
                    }
                }
                frame_completions.push_back(std::move(fc));
                last_comp_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
                ctrl->comp_cons = ctrl->comp_cons + 1U;
                progress = true;
            }

            /* 2. Reap Type-B owner releases */
            while (ctrl->owner_rel_cons != ctrl->owner_rel_prod) {
                uint32_t ridx = ctrl->owner_rel_cons & RND1_OWNER_REL_RING_MASK;
                uint32_t oid  = ctrl->owner_rel_ring[ridx].owner_id;
                uint32_t gen  = ctrl->owner_rel_ring[ridx].generation;
                if (oid >= RND1_AGG_OWNER_COUNT || !owner_in_use[oid] ||
                    owner_gen[oid] != gen || ctrl->owners[oid].refs != 0U) {
                    owner_err = true;
                } else {
                    owner_in_use[oid] = false;
                    ctrl->owners[oid].state = UNI_OWNER_FREE;
                    ++free_owners;
                    ++owners_released_count;
                    owner_free_ev.notify(sc_core::SC_ZERO_TIME);
                }
                const uint32_t parsed_f = uint32_t(ctrl->owner_rel_ring[ridx].frames_parsed);
                owner_parsed_frames[{oid, gen}] = parsed_f;
                owner_releases.push_back({
                    {"owner_id",        oid},
                    {"generation",      gen},
                    {"frames_parsed",   parsed_f},
                    {"err_offset",      uint32_t(ctrl->owner_rel_ring[ridx].err_offset)},
                    {"usb_term_bytes",  uint32_t(ctrl->owner_rel_ring[ridx].usb_term_bytes)},
                    {"rndis_pad_bytes", uint32_t(ctrl->owner_rel_ring[ridx].rndis_pad_bytes)}
                });
                ctrl->owner_rel_cons = ctrl->owner_rel_cons + 1U;
                progress = true;
            }

            /* 3. Reap DL RNDIS TX SG aggregate completions */
            while (ctrl->tx_comp_cons != ctrl->tx_comp_prod) {
                uint32_t tidx   = ctrl->tx_comp_cons & RND1_TX_COMP_RING_MASK;
                uint32_t tslot  = ctrl->tx_comp_ring[tidx].tx_slot;
                uint32_t tbytes = ctrl->tx_comp_ring[tidx].total_bytes;
                if (tbytes > RND1_AGG_SLOT_BYTES || tslot >= RND1_AGG_OWNER_COUNT) {
                    buf_overflow_err = true;
                    std::cerr << "[VP++ RNDIS] ERROR: DL TX aggregate " << tbytes
                              << " B exceeds 16 KiB slot\n";
                }
                if (tbytes > max_tx_agg_bytes) max_tx_agg_bytes = tbytes;
                const uint32_t req_id_cur = uint32_t(ctrl->tx_comp_ring[tidx].req_id);
                auto pit = pending_dl_tx_stats.find(req_id_cur);
                if (pit != pending_dl_tx_stats.end()) {
                    dl_l3_bytes_total += pit->second.first;
                    dl_fwd_frames     += pit->second.second;
                    pending_dl_tx_stats.erase(pit);
                }
                const double tx_now_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
                for (auto it = dl_frame_tx_req.begin(); it != dl_frame_tx_req.end(); ) {
                    if (it->second == req_id_cur) {
                        auto ait = frame_arrival_us.find(it->first);
                        if (ait != frame_arrival_us.end()) {
                            dl_lat_us.push_back(std::max(0.0, tx_now_us - ait->second));
                        }
                        auto oit = frame_orig_arrival_us.find(it->first);
                        if (oit != frame_orig_arrival_us.end()) {
                            dl_e2e_lat_us.push_back(std::max(0.0, tx_now_us - oit->second));
                        }
                        it = dl_frame_tx_req.erase(it);
                    } else {
                        ++it;
                    }
                }
                const uint32_t safe_bytes = std::min<uint32_t>(tbytes, RND1_AGG_SLOT_BYTES);
                const uint32_t tbase = RND1_TX_AGG_POOL_BASE + (tslot & RND1_AGG_OWNER_MASK) * RND1_AGG_SLOT_BYTES;
                const uint8_t* ptr = hyperram.raw_ptr() + (tbase - HYPERRAM_BASE);
                dl_wire_bytes_total += tbytes;
                tx_completions.push_back({
                    {"req_id",          uint32_t(ctrl->tx_comp_ring[tidx].req_id)},
                    {"tx_slot",         tslot},
                    {"batch_id",        uint32_t(ctrl->tx_comp_ring[tidx].batch_id)},
                    {"frame_count",     uint32_t(ctrl->tx_comp_ring[tidx].frame_count)},
                    {"total_bytes",     tbytes},
                    {"usb_term_bytes",  uint32_t(ctrl->tx_comp_ring[tidx].usb_term_bytes)},
                    {"rndis_pad_bytes", uint32_t(ctrl->tx_comp_ring[tidx].rndis_pad_bytes)},
                    {"sg_segs",         uint32_t(ctrl->tx_comp_ring[tidx].sg_segs)},
                    {"wire_hex",        bytes_to_hex(ptr, safe_bytes)}
                });
                ctrl->tx_comp_cons = ctrl->tx_comp_cons + 1U;
                progress = true;
            }

            const bool ul_all_done = (owners_released_count == target_owners) &&
                                     (dtd_hook.submitted == dtd_hook.retired);
            const bool dl_all_done = (ctrl->dl_batch_cons == target_dl_batches) &&
                                     (dl_frames_done == sc.total_expected_dl_frames);
            if (ul_all_done && dl_all_done &&
                ctrl->comp_cons == ctrl->comp_prod &&
                ctrl->owner_rel_cons == ctrl->owner_rel_prod &&
                ctrl->tx_comp_cons == ctrl->tx_comp_prod) {
                sim_done = true;
                ctrl->shutdown = 1U;
                trigger_mei_doorbell();
                wait(2.0, sc_core::SC_US);
                sc_core::sc_stop();
                return;
            }
            if (!progress) wait(0.5, sc_core::SC_US);
        }
    }
};

}  // namespace

int run_n22_elf_rndis_replay(const N22Boot& boot, const std::string& trace,
                             const std::string& scenario_path, const std::string& out_json_path,
                             double mhz, double sim_us,
                             AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                             HyperRamTlm& hyperram, CellularDtdTlm& dtd) {
    RndisScenario sc = load_rndis_scenario(scenario_path, sram, hyperram);

    const double period_ns = 1000.0 / mhz;
    const sc_core::sc_time period(period_ns, sc_core::SC_NS);
    tlm::tlm_global_quantum::instance().set(period * 10);
    VPPP_PROPERTY_SET("ISS", "clock_cycle_period", sc_core::sc_time, period);
    VPPP_PROPERTY_SET("ISS", "use_legacy_instr_clock_cycle_model", uint64_t, 0);
    SimpleMemTlm ilm("n22_ilm", N22_ILM_SIZE, 0, 1600);
    LocalMemory code(ilm, N22_ILM_BASE);
    LocalMemory data(dlm, N22_DLM_BASE);
    std::memset(dlm.raw_ptr(), 0, dlm.size());
    const uint32_t entry = load_image(boot.elf, code, data);

    RV_ISA_Config isa(true);
    isa.cfg = csr_misa::E | csr_misa::M | csr_misa::A | csr_misa::C;
    rv32::ISS cpu(&isa, 2);
    rv32::CombinedMemoryInterface memory("n22_memory", cpu);
    memory.bus_lock = std::make_shared<BusLock>();
    memory.dmi_enable(false);

    N22TimingCounters timing_stats;
    N22LocalBus local_bus("n22_local_bus", dlm, N22_DLM_BASE, period, timing_stats);
    memory.isock.bind(local_bus.cpu_sock);
    local_bus.ext_sock.bind(bus.in_sock);

    bus.out_sock.bind(ilm.target_sock);
    bus.add_route(code.base, code.get_size(), 7);
    ExitPort exit("n22_exit", cpu);
    bus.out_sock.bind(exit.socket);
    bus.add_route(TRACE_MMIO_BASE, 4, 8);

    TimeSource timer;
    InstructionPort instructions(memory, cpu, boot.trace_insns, &ilm, N22_ILM_BASE, &timing_stats);
    cpu.init(&instructions, false, &memory, false, &timer, entry, data.base + data.get_size());
    cpu.block_on_wfi(boot.irq_mode != "poll");
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);

    RndisDtdHook dtd_hook;
    dtd.rndis_dtd = &dtd_hook;

    FwRndisReplayHost host("fw_rndis_replay_host", dlm, hyperram, sc, timing_stats,
                           period_ns, cpu, boot.irq_mode, boot.tick_us, boot.bg_cycles, dtd_hook);
    local_bus.on_active_flag   = [&](uint32_t f, sc_core::sc_time ts) { host.handle_active_flag(f, ts); };
    local_bus.on_phase_hook    = [&](uint32_t v, sc_core::sc_time ts) { host.handle_phase_hook(v, ts); };
    instructions.on_trap_enter = [&](sc_core::sc_time ts) { host.handle_trap_enter(ts); };
    instructions.on_trap_exit  = [&](sc_core::sc_time ts) { host.handle_trap_exit(ts); };
    local_bus.on_irq_ack       = [&](uint32_t mask) {
        if (mask & 1U) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    sc_core::sc_start(sim_us, sc_core::SC_US);
    PerfettoTracer::instance().dump_json(trace);

    const auto* ctrl = reinterpret_cast<const volatile n22_rndis_ctrl_t*>(dlm.raw_ptr() + RND1_DLM_CTRL_OFFSET);
    const double cpu_busy_us = host.total_active_ns * 1e-3;
    const double unwrap_us   = host.unwrap_ns * 1e-3;
    const double nat_us      = host.nat_ns * 1e-3;
    const double encap_us    = host.encap_ns * 1e-3;
    const double dma_us      = host.dma_ns * 1e-3;
    const double sched_us    = host.sched_ns * 1e-3;
    const double isr_us      = host.isr_ns * 1e-3;
    const double win_start   = host.have_first_active ? host.first_active_us : 0.0;
    const double win_end     = std::max(host.last_comp_us, host.last_active_exit_us);
    const double span_us     = (win_end > win_start) ? (win_end - win_start) : 1e-6;
    const double idle_us     = (span_us > cpu_busy_us) ? (span_us - cpu_busy_us) : 0.0;
    const double util_pct    = std::min(100.0, (cpu_busy_us / span_us) * 100.0);
    const double headroom_pct = std::max(0.0, 100.0 - util_pct);
    const uint32_t total_frames = host.ul_frames_done + host.dl_frames_done;
    const double cyc_per_us  = mhz;

    auto pct_of = [](std::vector<double> v, double p) -> double {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        size_t idx = size_t(std::min<double>(double(v.size() - 1), std::floor(p * double(v.size() - 1))));
        return v[idx];
    };
    const double ul_p99_us      = pct_of(host.ul_lat_us, 0.99);
    const double ul_p999_us     = pct_of(host.ul_lat_us, 0.999);
    const double dl_p99_us      = pct_of(host.dl_lat_us, 0.99);
    const double dl_p999_us     = pct_of(host.dl_lat_us, 0.999);
    const double ul_e2e_p99_us  = pct_of(host.ul_e2e_lat_us, 0.99);
    const double ul_e2e_p999_us = pct_of(host.ul_e2e_lat_us, 0.999);
    const double dl_e2e_p99_us  = pct_of(host.dl_e2e_lat_us, 0.99);
    const double dl_e2e_p999_us = pct_of(host.dl_e2e_lat_us, 0.999);
    double mean_agg_wait_us = 0.0;
    if (!host.agg_wait_us.empty()) {
        double s = 0.0;
        for (double w : host.agg_wait_us) s += w;
        mean_agg_wait_us = s / double(host.agg_wait_us.size());
    }
    const double p99_agg_wait_us = pct_of(host.agg_wait_us, 0.99);
    const double sw_cache_hit_pct = host.sw_cache_lookups
        ? (100.0 * double(host.sw_cache_hits) / double(host.sw_cache_lookups)) : 0.0;
    const double dma1_per_frame = total_frames
        ? (double(host.dma1_kicks_total) / double(total_frames)) : 0.0;

    bool ul_count_ok = (host.owner_expected_frames.size() == sc.ul_aggs.size());
    for (const auto& kv : host.owner_expected_frames) {
        const auto& key = kv.first;
        const bool has_exp = kv.second.first;
        const uint32_t exp_cnt = kv.second.second;
        auto pit = host.owner_parsed_frames.find(key);
        if (pit == host.owner_parsed_frames.end()) {
            ul_count_ok = false;
            break;
        }
        const uint32_t parsed_cnt = pit->second;
        const uint32_t comp_cnt = host.owner_comp_count.count(key) ? host.owner_comp_count.at(key) : 0U;
        if (parsed_cnt != comp_cnt) {
            ul_count_ok = false;
            break;
        }
        if (has_exp && (parsed_cnt != exp_cnt || comp_cnt != exp_cnt)) {
            ul_count_ok = false;
            break;
        }
    }
    const bool dl_count_ok = (host.dl_frames_done == sc.total_expected_dl_frames);

    nlohmann::json dtd_map = nlohmann::json::object();
    for (const auto& kv : host.dtd_l3_hex_by_frame) {
        dtd_map[std::to_string(kv.first)] = kv.second;
    }

    nlohmann::json out = {
        {"abi_ok",                  host.abi_ok},
        {"sim_done",                host.sim_done},
        {"owner_err",               host.owner_err},
        {"n22_mhz",                 mhz},
        {"irq_mode",                boot.irq_mode},
        {"tick_us",                 boot.tick_us},
        {"bg_cycles",               boot.bg_cycles},
        {"coalesce_dtd_irq",        sc.coalesce_dtd_irq},
        {"buf_overflow_err",        host.buf_overflow_err},
        {"ul_count_ok",             ul_count_ok},
        {"dl_count_ok",             dl_count_ok},
        {"expected_ul_frames",      sc.total_expected_ul_frames},
        {"expected_dl_frames",      sc.total_expected_dl_frames},
        {"ul_frames_done",          host.ul_frames_done},
        {"dl_frames_done",          host.dl_frames_done},
        {"ul_fwd_frames",           host.ul_fwd_frames},
        {"dl_fwd_frames",           host.dl_fwd_frames},
        {"total_frames",            total_frames},
        {"ul_wire_bytes",           host.ul_wire_bytes_total},
        {"ul_l3_bytes",             host.ul_l3_bytes_total},
        {"dl_in_l3_bytes",          host.dl_in_l3_bytes_total},
        {"dl_l3_bytes",             host.dl_l3_bytes_total},
        {"dl_wire_bytes",           host.dl_wire_bytes_total},
        {"ul_p99_us",               ul_p99_us},
        {"ul_p999_us",              ul_p999_us},
        {"dl_p99_us",               dl_p99_us},
        {"dl_p999_us",              dl_p999_us},
        {"ul_e2e_p99_us",           ul_e2e_p99_us},
        {"ul_e2e_p999_us",          ul_e2e_p999_us},
        {"dl_e2e_p99_us",           dl_e2e_p99_us},
        {"dl_e2e_p999_us",          dl_e2e_p999_us},
        {"mean_agg_wait_us",        mean_agg_wait_us},
        {"p99_agg_wait_us",         p99_agg_wait_us},
        {"dma1_kicks_total",        host.dma1_kicks_total},
        {"dma1_kicks_per_frame",    dma1_per_frame},
        {"sw_cache_hit_rate_pct",   sw_cache_hit_pct},
        {"peak_ul_owners",          host.peak_ul_owners},
        {"peak_dl_slots",           host.peak_dl_slots},
        {"ul_backpressure_count",   host.ul_backpressure_count},
        {"dl_backpressure_count",   host.dl_backpressure_count},
        {"ul_owner_wait_us",        host.ul_owner_wait_us},
        {"dl_slot_wait_us",         host.dl_slot_wait_us},
        {"dma_wait_us",             dma_us},
        {"max_tx_agg_bytes",        host.max_tx_agg_bytes},
        {"tx_agg_splits",           uint32_t(ctrl->fw_tx_agg_splits)},
        {"span_us",                 span_us},
        {"cpu_busy_us",             cpu_busy_us},
        {"idle_us",                 idle_us},
        {"cpu_util_pct",            util_pct},
        {"cpu_headroom_pct",        headroom_pct},
        {"ul_l3_mbps",              (host.ul_l3_bytes_total * 8.0) / span_us},
        {"dl_l3_mbps",              (host.dl_l3_bytes_total * 8.0) / span_us},
        {"total_l3_mbps",           ((host.ul_l3_bytes_total + host.dl_l3_bytes_total) * 8.0) / span_us},
        {"usb_wire_mb_s",           double(host.ul_wire_bytes_total + host.dl_wire_bytes_total) / span_us},
        {"phase_us", {
            {"unwrap_us", unwrap_us},
            {"nat_us",    nat_us},
            {"encap_us",  encap_us},
            {"dma_us",    dma_us},
            {"sched_us",  sched_us},
            {"isr_us",    isr_us}
        }},
        {"phase_cycles_per_frame", {
            {"unwrap", total_frames ? (unwrap_us * cyc_per_us / total_frames) : 0.0},
            {"nat",    total_frames ? (nat_us    * cyc_per_us / total_frames) : 0.0},
            {"encap",  total_frames ? (encap_us  * cyc_per_us / total_frames) : 0.0},
            {"dma",    total_frames ? (dma_us    * cyc_per_us / total_frames) : 0.0},
            {"sched",  total_frames ? (sched_us  * cyc_per_us / total_frames) : 0.0},
            {"isr",    total_frames ? (isr_us    * cyc_per_us / total_frames) : 0.0},
            {"total",  total_frames ? (cpu_busy_us * cyc_per_us / total_frames) : 0.0}
        }},
        {"fw_counters", {
            {"wfi_count",           uint32_t(ctrl->fw_wfi_count)},
            {"ext_irq_count",       uint32_t(ctrl->fw_ext_irq_count)},
            {"timer_irq_count",     uint32_t(ctrl->fw_timer_irq_count)},
            {"isr_mcycle_total",    host.total_isr_mcycle},
            {"dl_preemptions",      uint32_t(ctrl->fw_dl_preemptions)},
            {"static_fast_rejects", uint32_t(ctrl->fw_static_fast_rejects)},
            {"static_mask_hits",    uint32_t(ctrl->fw_static_mask_hits)},
            {"ul_frames_parsed",    uint32_t(ctrl->fw_ul_frames_parsed)},
            {"ul_agg_errors",       uint32_t(ctrl->fw_ul_agg_errors)},
            {"dl_tx_batches",       uint32_t(ctrl->fw_dl_tx_batches)},
            {"dl_tx_sg_segs",       uint32_t(ctrl->fw_dl_tx_sg_segs)},
            {"owner_releases",      uint32_t(ctrl->fw_owner_releases)},
            {"ref_underflows",      uint32_t(ctrl->fw_ref_underflows)},
            {"dma_err_count",       uint32_t(ctrl->fw_dma_err_count)},
            {"tx_aborts",           uint32_t(ctrl->fw_tx_aborts)},
            {"free_owners_end",     host.free_owners},
            {"min_free_owners",     host.min_free_owners},
            {"dtd_submitted",       dtd_hook.submitted},
            {"dtd_retired",         dtd_hook.retired}
        }},
        {"frame_completions", host.frame_completions},
        {"owner_releases",    host.owner_releases},
        {"tx_completions",    host.tx_completions},
        {"dtd_l3_hex",        dtd_map}
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << out.dump(2) << "\n";
    }

    const bool ok = host.abi_ok && host.sim_done && !host.owner_err && !host.buf_overflow_err &&
                    ul_count_ok && dl_count_ok &&
                    (ctrl->fw_ref_underflows == 0U) &&
                    (host.free_owners == RND1_AGG_OWNER_COUNT);
    std::cout << "[VP++ RNDIS Replay] " << (ok ? "PASS" : "FAIL")
              << " ul_frames=" << host.ul_frames_done
              << " dl_frames=" << host.dl_frames_done
              << " total_l3_mbps=" << std::fixed << std::setprecision(2) << out["total_l3_mbps"].get<double>()
              << " cyc/frame=" << std::setprecision(1) << out["phase_cycles_per_frame"]["total"].get<double>()
              << " headroom=" << headroom_pct << "%"
              << " ext_irq=" << ctrl->fw_ext_irq_count
              << " owners_rel=" << ctrl->fw_owner_releases << "/" << sc.ul_aggs.size()
              << "\n";
    return ok ? 0 : 1;
}

} // namespace u380
