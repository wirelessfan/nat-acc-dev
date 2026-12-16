#pragma once
/**
 * @file n22_sdio_host.hpp
 * @brief V0.9.5.2 VP++ Host Harness for Real N22 SDIO Wi-Fi (DW/D40L ADMA) + USB RNDIS Dual-Interface Replay ('SDI1').
 *
 * Included by n22_vp.cpp so it shares N22LocalBus, InstructionPort, and exact
 * trap-entry..MRET ISR accounting without touching V0.9.3/V0.9.4 'BID3' or V0.9.5.1 'RND1'.
 *
 * Models:
 *   1. Two SDIO chip profiles: aic_dw_adma (25 MB/s, byte3=0x00) and aic_d40l_adma (50 MB/s, byte3=CRC-8 poly 0x07).
 *   2. Half-duplex USB & SDIO CMD53 bus queues with 512 B CMD53 block transfer and 2 reserved TX credits.
 *   3. 3-stage uni_netbuf Type-B TX lifecycle: Stage 1 DMA2 complete -> Stage 2 CMD53 complete -> Stage 3 chip 0x12 confirm.
 *   4. True egress completed throughput (Mbps), bus efficiency, CPU/USB/SDIO/DMA/HyperRAM busy %, and E2E P99/P99.9 latency.
 */

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "n22_sdio_abi.h"
#include "models/cellular_dtd_tlm.hpp"
#include "models/cmd_rsp_dma1_tlm.hpp"
#include "models/dw_axi_dmac_tlm.hpp"

namespace u380 {

struct SdioUlAggInput {
    uint32_t batch_id = 0;
    double   arrival_us = 0.0;
    uint32_t first_frame_id = 0;
    uint32_t expected_frames = 0;
    bool     has_expected_frames = false;
    uint32_t now_tick = 1;
    uint32_t src_port = DP_PORT_SDIO_WIFI; /* 0=PURE_L3, 1=USB_RNDIS, 2=WIFI_SDIO */
    std::vector<uint8_t> wire_bytes;
    std::vector<double>  frame_arrivals_us;
};

struct SdioDlBatchInput {
    uint32_t batch_id = 0;
    double   arrival_us = 0.0;
    uint32_t first_frame_id = 0;
    uint32_t now_tick = 1;
    std::vector<std::vector<uint8_t>> l3_packets;
    std::vector<double>               frame_arrivals_us;
};

struct SdioScenario {
    uint32_t wan_ip = 0xCB00710AU;
    uint32_t dtd_depth = 4U;
    double   dtd_us = 3.0;
    uint32_t usb_term_policy = 1U;
    bool     coalesce_dtd_irq = true;

    /* SDIO chip & bus parameters */
    uint32_t sdio_chip_profile = SDI1_CHIP_D40L_ADMA; /* 0=aic_dw_adma, 1=aic_d40l_adma */
    double   sdio_rate_mb_s = 50.0;
    double   sdio_cmd53_us = 3.0;
    double   sdio_cfm_us = 15.0;
    uint32_t sdio_init_credits = 32U;
    uint32_t sdio_reserved_credits = 2U;
    uint32_t sdio_max_frames = 28U;
    uint32_t sdio_adma_max_descs = SDI1_ADMA_MAX_DESCS;
    uint32_t inject_dma2_err_nth = 0U;
    std::string sdio_cfm_mode = "timer"; /* "timer" (chip model) or "rx_0x12" (strict RX 0x12 confirm only) */
    double   sdio_block_gap_us = 0.0;    /* V0.9.5.3: per-512B-block inter-block gap */
    double   sdio_turnaround_us = 0.0;   /* V0.9.5.3: half-duplex RX<->TX turnaround overhead */
    double   sdio_chip_sched_us = 0.0;   /* V0.9.5.3: chip-side CMD53 scheduling overhead */
    bool     sdio_rx_0x12_inject = false;/* V0.9.5.3: real in-band 0x12 RX confirm injection */
    std::string sdio_cfm_policy = "per_batch"; /* per_batch | coalesced | piggyback | piggyback_hybrid */
    uint32_t sdio_cfm_coalesce_batches = 4U;   /* coalesced: flush after N TX batches */
    double   sdio_cfm_timeout_us = 150.0;      /* coalesced / piggyback_hybrid: max confirm hold time */
    uint32_t sdio_cfm_low_credit_thresh = 8U;  /* piggyback_hybrid: emergency flush when usable <= thresh */
    uint32_t dma2_mode = SDI1_DMA2_MODE_SYNC; /* V0.9.5.3: 0=sync, 1=async, 2=hw_sg */
    uint32_t punt_ring_cap = SDI1_PUNT_RING_SIZE; /* V0.9.6: N22->N45 PUNT ring depth (1..32) */
    double   punt_n45_service_us = 0.0;           /* V0.9.6: N45 slow-path service time per PUNT (us) */
    bool     punt_auto_install = false;           /* V0.9.6 B2: N45 event-driven flow_add on UL first-pkt PUNT */
    uint32_t punt_install_base_idx = 100U;        /* V0.9.6 B2: starting NAT flow idx for N45 auto-install */
    std::set<uint32_t> sdio_drop_cfm_hostids;     /* V0.9.6 B2: fault injection - drop chip 0x12 confirms for these hostids */
    double   sdio_cfm_watchdog_us = 0.0;          /* V0.9.6 B2: 0=disabled; >0=reclaim lost in-flight hostids after timeout */

    /* USB bus parameters */
    double   usb_rate_mb_s = 48.0;
    double   usb_setup_us = 2.0;

    struct CtrlEvent {
        double         time_us = 0.0;
        std::string    type; /* flow_add | flow_evict | client_update | static_update | full_cache_inv */
        nlohmann::json payload;
    };
    std::vector<SdioUlAggInput>   ul_aggs;
    std::vector<SdioDlBatchInput> dl_batches;
    std::vector<CtrlEvent>        ctrl_events;
    uint32_t total_expected_ul_frames = 0;
    uint32_t total_expected_dl_frames = 0;
    nlohmann::json raw;
};

static SdioScenario load_sdio_scenario(const std::string& path, SimpleMemTlm& sram, HyperRamTlm& hyperram) {
    std::ifstream ifs(path);
    if (!ifs) throw std::runtime_error("Cannot open SDIO scenario: " + path);
    nlohmann::json j;
    ifs >> j;

    SdioScenario sc;
    sc.raw = j;
    sc.wan_ip           = j.value("wan_ip", 0xCB00710AU);
    sc.dtd_depth        = j.value("dtd_depth", 4U);
    sc.dtd_us           = j.value("dtd_us", 3.0);
    sc.usb_term_policy  = j.value("usb_term_policy", 1U);
    sc.coalesce_dtd_irq = j.value("coalesce_dtd_irq", true);

    sc.sdio_chip_profile     = j.value("sdio_chip_profile", uint32_t(SDI1_CHIP_D40L_ADMA));
    const double default_sdio_mb_s = (sc.sdio_chip_profile == SDI1_CHIP_DW_ADMA) ? 25.0 : 50.0;
    sc.sdio_rate_mb_s        = j.value("sdio_rate_mb_s", default_sdio_mb_s);
    sc.sdio_cmd53_us         = j.value("sdio_cmd53_us", 3.0);
    sc.sdio_cfm_us           = j.value("sdio_cfm_us", 15.0);
    sc.sdio_init_credits     = j.value("sdio_init_credits", 32U);
    sc.sdio_reserved_credits = j.value("sdio_reserved_credits", 2U);
    sc.sdio_max_frames       = j.value("sdio_max_frames", 28U);
    sc.sdio_adma_max_descs   = j.value("sdio_adma_max_descs", uint32_t(SDI1_ADMA_MAX_DESCS));
    sc.inject_dma2_err_nth   = j.value("inject_dma2_err_nth", 0U);
    sc.sdio_cfm_mode         = j.value("sdio_cfm_mode", std::string("timer"));
    sc.sdio_block_gap_us     = j.value("sdio_block_gap_us", 0.0);
    sc.sdio_turnaround_us    = j.value("sdio_turnaround_us", 0.0);
    sc.sdio_chip_sched_us    = j.value("sdio_chip_sched_us", 0.0);
    sc.sdio_rx_0x12_inject        = j.value("sdio_rx_0x12_inject", false);
    sc.sdio_cfm_policy            = j.value("sdio_cfm_policy", std::string("per_batch"));
    sc.sdio_cfm_coalesce_batches  = j.value("sdio_cfm_coalesce_batches", 4U);
    sc.sdio_cfm_timeout_us        = j.value("sdio_cfm_timeout_us", 150.0);
    sc.sdio_cfm_low_credit_thresh = j.value("sdio_cfm_low_credit_thresh", 8U);
    sc.dma2_mode                  = j.value("dma2_mode", uint32_t(SDI1_DMA2_MODE_SYNC));
    sc.punt_ring_cap              = j.value("punt_ring_cap", uint32_t(SDI1_PUNT_RING_SIZE));
    sc.punt_n45_service_us        = j.value("punt_n45_service_us", 0.0);
    sc.punt_auto_install          = j.value("punt_auto_install", false);
    sc.punt_install_base_idx      = j.value("punt_install_base_idx", 100U);
    sc.sdio_cfm_watchdog_us       = j.value("sdio_cfm_watchdog_us", 0.0);
    if (j.contains("sdio_drop_cfm_hostids")) {
        for (const auto& h : j["sdio_drop_cfm_hostids"]) {
            sc.sdio_drop_cfm_hostids.insert(h.get<uint32_t>());
        }
    }
    sc.usb_rate_mb_s         = j.value("usb_rate_mb_s", 48.0);
    sc.usb_setup_us          = j.value("usb_setup_us", 2.0);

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
            clients[idx].dst_port   = uint8_t(c.value("dst_port", uint32_t(DP_PORT_SDIO_WIFI)));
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
            const uint8_t cidx    = uint8_t(r.value("client_idx", 0U));
            srules[si].client_idx = cidx;
            srules[si].flags      = uint8_t(r.value("flags", 1U));
            const uint8_t def_gen = clients[cidx & 0x0FU].client_gen;
            srules[si].client_gen = uint8_t(r.value("client_gen", uint32_t(def_gen)));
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

    /* 4. Load UL Aggregates */
    if (j.contains("ul_aggregates")) {
        for (const auto& a : j["ul_aggregates"]) {
            SdioUlAggInput u;
            u.batch_id            = a.value("batch_id", 0U);
            u.arrival_us          = a.value("arrival_us", 0.0);
            u.first_frame_id      = a.value("first_frame_id", 0U);
            u.has_expected_frames = a.contains("expected_frames");
            u.expected_frames     = a.value("expected_frames", 0U);
            u.now_tick            = a.value("now_tick", 1U);
            u.src_port            = a.value("src_port", uint32_t(DP_PORT_SDIO_WIFI));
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
            SdioDlBatchInput b;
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

    if (j.contains("ctrl_events")) {
        for (const auto& ce : j["ctrl_events"]) {
            SdioScenario::CtrlEvent ev;
            ev.time_us = ce.value("time_us", 0.0);
            ev.type    = ce.value("type", std::string(""));
            ev.payload = ce;
            sc.ctrl_events.push_back(std::move(ev));
        }
        std::stable_sort(sc.ctrl_events.begin(), sc.ctrl_events.end(),
                         [](const SdioScenario::CtrlEvent& a, const SdioScenario::CtrlEvent& b) {
                             return a.time_us < b.time_us;
                         });
    }
    return sc;
}

namespace {

struct HalfDuplexBus {
    struct Record {
        double start_us;
        double end_us;
        uint32_t bus_bytes;
        int dir;       /* 0=none, 1=RX, 2=TX */
        bool is_ctrl;
        double extra_ctrl_us;
    };

    bool busy = false;
    sc_core::sc_event free_ev;
    double total_busy_us = 0.0;
    double total_wait_us = 0.0;
    uint32_t transfers = 0;
    uint32_t wait_count = 0;
    int last_dir = 0;

    /* V0.9.5.3 SDIO timing breakdown */
    double cmd_total_us = 0.0;
    double gap_total_us = 0.0;
    double sched_total_us = 0.0;
    double turnaround_total_us = 0.0;
    uint32_t turnaround_count = 0;
    double data_total_us = 0.0;
    double cfm_0x12_bus_us = 0.0;
    double cfm_standalone_bus_us = 0.0;
    uint32_t piggyback_extra_blocks = 0U;
    double piggyback_extra_data_us = 0.0;
    double piggyback_extra_gap_us = 0.0;
    double piggyback_extra_us = 0.0;

    std::vector<Record> records;

    void transfer_ex(double data_us, double cmd_us, double gap_us,
                     double sched_us, double turnaround_us_cfg,
                     uint32_t bus_bytes, int dir, bool is_ctrl = false,
                     double extra_ctrl_us = 0.0) {
        const sc_core::sc_time t0 = sc_core::sc_time_stamp();
        if (busy) {
            ++wait_count;
            while (busy) sc_core::wait(free_ev);
            total_wait_us += (sc_core::sc_time_stamp() - t0).to_seconds() * 1e6;
        }
        const double ta_us = (last_dir != 0 && dir != 0 && last_dir != dir && turnaround_us_cfg > 0.0)
            ? turnaround_us_cfg : 0.0;
        const double dur_us = cmd_us + gap_us + sched_us + ta_us + data_us;
        if (dur_us <= 0.0) return;
        busy = true;
        const double s_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
        sc_core::wait(dur_us, sc_core::SC_US);
        const double e_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
        records.push_back({s_us, e_us, bus_bytes, dir, is_ctrl, extra_ctrl_us});
        total_busy_us += dur_us;
        cmd_total_us += cmd_us;
        gap_total_us += gap_us;
        sched_total_us += sched_us;
        if (ta_us > 0.0) {
            turnaround_total_us += ta_us;
            ++turnaround_count;
        }
        data_total_us += data_us;
        if (is_ctrl) {
            cfm_0x12_bus_us += dur_us;
            cfm_standalone_bus_us += dur_us;
        } else if (extra_ctrl_us > 0.0) {
            cfm_0x12_bus_us += extra_ctrl_us;
        }
        if (dir != 0) last_dir = dir;
        ++transfers;
        busy = false;
        free_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void transfer(double dur_us, uint32_t bus_bytes = 0, int dir = 0) {
        transfer_ex(dur_us, 0.0, 0.0, 0.0, 0.0, bus_bytes, dir, false);
    }

    double busy_in_window(double win_start_us, double win_end_us) const {
        double sum = 0.0;
        for (const auto& r : records) {
            const double a = std::max(r.start_us, win_start_us);
            const double b = std::min(r.end_us, win_end_us);
            if (b > a) sum += (b - a);
        }
        return sum;
    }

    double standalone_ctrl_busy_in_window(double win_start_us, double win_end_us) const {
        double sum = 0.0;
        for (const auto& r : records) {
            if (!r.is_ctrl) continue;
            const double a = std::max(r.start_us, win_start_us);
            const double b = std::min(r.end_us, win_end_us);
            if (b > a) sum += (b - a);
        }
        return sum;
    }

    double piggyback_ctrl_busy_in_window(double win_start_us, double win_end_us) const {
        double sum = 0.0;
        for (const auto& r : records) {
            if (r.is_ctrl || r.extra_ctrl_us <= 0.0) continue;
            const double dur = r.end_us - r.start_us;
            if (dur <= 0.0) continue;
            const double a = std::max(r.start_us, win_start_us);
            const double b = std::min(r.end_us, win_end_us);
            if (b > a) sum += r.extra_ctrl_us * ((b - a) / dur);
        }
        return sum;
    }

    double ctrl_busy_in_window(double win_start_us, double win_end_us) const {
        return standalone_ctrl_busy_in_window(win_start_us, win_end_us) +
               piggyback_ctrl_busy_in_window(win_start_us, win_end_us);
    }

    double bus_bytes_in_window(double win_start_us, double win_end_us) const {
        double sum = 0.0;
        for (const auto& r : records) {
            const double dur = r.end_us - r.start_us;
            if (dur <= 0.0 || r.bus_bytes == 0U) continue;
            const double a = std::max(r.start_us, win_start_us);
            const double b = std::min(r.end_us, win_end_us);
            if (b > a) {
                sum += double(r.bus_bytes) * ((b - a) / dur);
            }
        }
        return sum;
    }
};

struct SdioTxBusJob {
    uint32_t req_id = 0;
    uint32_t tx_slot = 0;
    uint32_t egress_port = 0;
    uint32_t frame_count = 0;
    uint32_t valid_bytes = 0;
    uint32_t bus_bytes = 0;
    uint32_t first_hostid = 0;
    size_t   tx_comp_idx = 0;
    uint64_t l3_bytes = 0;
    std::vector<uint32_t> frame_ids;
};

struct SdioCfmJob {
    sc_core::sc_time due;
    std::vector<uint32_t> hostids;
};

struct InflightHostidInfo {
    uint32_t frame_id = 0;
    uint32_t credits = 1;
    uint32_t batch_seq = 0;
    double   sent_us = 0.0;
};

struct PendingDlTxInfo {
    uint64_t l3_bytes = 0;
    uint32_t fwd_frames = 0;
    std::vector<uint32_t> frame_ids;
};

class FwSdioReplayHost : public sc_core::sc_module {
public:
    SimpleMemTlm& dlm;
    SimpleMemTlm& sram;
    HyperRamTlm&  hyperram;
    uint32_t      ctrl_events_applied = 0U;
    uint32_t      n45_punt_consumed = 0U;
    uint32_t      n45_punt_peak_depth = 0U;
    double        n45_punt_busy_us = 0.0;
    uint32_t      n45_flows_installed = 0U;
    uint32_t      n45_flows_dedup = 0U;
    uint32_t      n45_next_flow_idx = 100U;
    struct N45FlowKey {
        uint32_t lan_ip;
        uint32_t rem_ip;
        uint16_t lan_port;
        uint16_t rem_port;
        uint8_t  proto;
        bool operator<(const N45FlowKey& o) const {
            if (lan_ip != o.lan_ip) return lan_ip < o.lan_ip;
            if (rem_ip != o.rem_ip) return rem_ip < o.rem_ip;
            if (lan_port != o.lan_port) return lan_port < o.lan_port;
            if (rem_port != o.rem_port) return rem_port < o.rem_port;
            return proto < o.proto;
        }
    };
    std::map<N45FlowKey, uint16_t> n45_installed_flows;
    SdioScenario& sc;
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
    bool buf_overflow_err = false;
    bool tx_slot_err = false;
    bool hostid_err = false;
    std::array<bool, SDI1_AGG_OWNER_COUNT> tx_slot_in_use_host{};
    std::set<uint32_t> inflight_hostids;
    sc_core::sc_event fw_booted_ev;
    sc_core::sc_event owner_free_ev;

    /* Half-duplex USB & SDIO buses */
    HalfDuplexBus usb_bus;
    HalfDuplexBus sdio_bus;
    std::deque<SdioTxBusJob> usb_tx_queue;
    std::deque<SdioTxBusJob> sdio_tx_queue;
    std::deque<SdioCfmJob>   sdio_cfm_queue;
    sc_core::sc_event usb_tx_ev;
    sc_core::sc_event sdio_tx_ev;
    sc_core::sc_event sdio_cfm_ev;
    sc_core::sc_event sdio_credit_ev;

    /* SDIO 2-credit reservation & 3-stage uni_netbuf lifecycle */
    uint32_t sdio_free_credits = 32U;
    uint32_t min_sdio_free_credits = 32U;
    uint32_t sdio_credit_underflows = 0U;
    uint32_t sdio_credit_backpressure_count = 0U;
    double   sdio_credit_wait_us = 0.0;
    bool     in_fw_credit_wait = false;
    sc_core::sc_time fw_credit_wait_start;
    double   fw_sdio_credit_wait_us = 0.0;
    uint32_t sdio_inflight_frames = 0U;
    uint32_t peak_sdio_inflight_frames = 0U;
    uint32_t sdio_timer_cfm_batches = 0U;
    uint32_t sdio_rx_0x12_cfm_msgs = 0U;
    uint32_t sdio_rx_0x11_msgs = 0U;
    uint32_t sdio_rx_0x13_msgs = 0U;
    uint32_t sdio_cfm_dropped_hostids = 0U;
    uint32_t sdio_cfm_watchdog_reclaims = 0U;
    uint32_t sdio_rx_0x12_cfm_frames = 0U;
    uint32_t sdio_rx_0x12_injected_msgs = 0U;
    uint32_t sdio_cfm_piggyback_msgs = 0U;
    uint32_t sdio_cfm_standalone_msgs = 0U;
    uint32_t sdio_cfm_emergency_flushes = 0U;
    uint32_t sdio_cfm_timeout_flushes = 0U;
    uint32_t sdio_cfm_coalesce_flushes = 0U;
    uint32_t sdio_cfm_tail_flushes = 0U;
    uint32_t injected_owners_count = 0U;
    std::vector<uint32_t> ready_cfm_hostids;
    uint32_t ready_cfm_batches = 0U;
    sc_core::sc_time ready_cfm_oldest_ts;
    bool ul_sdio_feeder_done = false;
    bool dl_feeder_done = false;
    uint32_t sdio_cfm_malformed_msgs = 0U;
    uint32_t sdio_cfm_dup_hostids = 0U;
    uint32_t sdio_cfm_unknown_hostids = 0U;
    uint32_t cfm_batch_seq_cursor = 0U;
    std::map<uint32_t, InflightHostidInfo> inflight_hostid_map;
    std::map<uint32_t, uint32_t> inflight_batch_remaining;
    std::set<uint32_t> seen_confirmed_hostids;
    uint32_t tx_aborted_batches = 0U;
    uint32_t tx_aborted_frames = 0U;
    std::vector<uint32_t> confirmed_hostids;
    std::vector<nlohmann::json> tx_aborts;

    uint32_t stage1_dma2_done_batches = 0U;
    uint32_t stage1_dma2_done_frames = 0U;
    uint32_t stage1_sdio_dma2_batches = 0U;
    uint32_t stage1_sdio_dma2_frames = 0U;
    uint32_t stage2_cmd53_done_batches = 0U;
    uint32_t stage2_cmd53_done_frames = 0U;
    uint32_t stage3_tx_cfm_done_batches = 0U;
    uint32_t stage3_tx_cfm_done_frames = 0U;

    /* Owner pool & DL slot PUNT ownership tracking */
    std::array<bool, SDI1_AGG_OWNER_COUNT> owner_in_use{};
    std::array<bool, SDI1_AGG_OWNER_COUNT> owner_parse_done{};
    std::array<uint32_t, SDI1_AGG_OWNER_COUNT> owner_gen{};
    std::array<uint32_t, SDI1_DL_SLOT_COUNT> dl_slot_gen_host{};
    uint32_t free_owners = SDI1_AGG_OWNER_COUNT;
    uint32_t min_free_owners = SDI1_AGG_OWNER_COUNT;
    uint32_t owners_released_count = 0;
    bool punt_err = false;

    /* Exact 5-phase + ISR telemetry */
    enum class Phase { IDLE, UNWRAP, NAT, ENCAP, DMA, SCHED, ISR };
    bool is_active = false;
    Phase phase = Phase::IDLE;
    struct TrapFrame {
        bool     woke_from_idle = false;
        Phase    saved_phase    = Phase::IDLE;
        uint64_t isr_start_cyc  = 0;
        bool     in_hw_isr      = true;
    };
    std::vector<TrapFrame> trap_stack;
    bool fw_active_requested = false;
    sc_core::sc_time phase_ts;
    sc_core::sc_time active_enter_ts;
    bool have_first_activity = false;
    double first_activity_us = 0.0;
    double last_active_exit_us = 0.0;
    double last_work_active_exit_us = 0.0;
    double last_egress_us = 0.0;
    double last_comp_us = 0.0;
    double last_cfm_us = 0.0;

    double total_active_ns = 0.0;
    double unwrap_ns = 0.0;
    double nat_ns    = 0.0;
    double encap_ns  = 0.0;
    double dma_ns    = 0.0;
    double sched_ns  = 0.0;
    double isr_ns    = 0.0;
    uint64_t total_isr_mcycle = 0;

    /* Captured outputs */
    std::vector<nlohmann::json> frame_completions;
    std::vector<nlohmann::json> owner_releases;
    std::vector<nlohmann::json> tx_completions;
    std::vector<nlohmann::json> cfm_msgs_rx;
    std::vector<nlohmann::json> punt_packets;
    std::map<uint32_t, std::string> dtd_l3_hex_by_frame;

    /* Counters & byte totals */
    uint32_t ul_frames_done = 0;
    uint32_t dl_frames_done = 0;
    uint32_t ul_fwd_frames = 0;
    uint32_t dl_fwd_frames = 0;
    uint64_t ul_l3_bytes_total = 0;
    uint64_t ul_usb_l3_bytes = 0;
    uint64_t ul_sdio_l3_bytes = 0;
    uint64_t dl_in_l3_bytes_total = 0;
    uint64_t egress_dl_usb_l3_bytes = 0;
    uint64_t egress_dl_sdio_l3_bytes = 0;
    uint64_t egress_dl_pure_l3_bytes = 0;

    uint64_t usb_rx_wire_bytes = 0;
    uint64_t usb_tx_wire_bytes = 0;
    uint64_t sdio_rx_valid_bytes = 0;
    uint64_t sdio_rx_bus_bytes = 0;
    uint64_t sdio_tx_valid_bytes = 0;
    uint64_t sdio_tx_bus_bytes = 0;

    uint64_t dma1_kicks_total = 0;
    uint32_t sw_cache_hits = 0;
    uint32_t sw_cache_lookups = 0;

    /* Backpressure & buffer occupancy */
    uint32_t peak_ul_owners = 0;
    uint32_t peak_dl_slots = 0;
    uint32_t ul_backpressure_count = 0;
    uint32_t dl_backpressure_count = 0;
    double   ul_owner_wait_us = 0.0;
    double   dl_slot_wait_us = 0.0;
    uint32_t max_tx_agg_bytes = 0;

    /* Per-frame latency tracking */
    std::map<uint32_t, double>   frame_orig_arrival_us;
    std::map<uint32_t, uint32_t> ul_frame_src_port;
    std::map<uint32_t, PendingDlTxInfo> pending_dl_tx_info;
    std::vector<double> ul_e2e_lat_us;
    std::vector<double> dl_e2e_lat_us;
    ResumeLatencyProfiler* resume_profiler = nullptr;
    std::vector<double> dl_usb_e2e_lat_us;
    std::vector<double> dl_sdio_e2e_lat_us;
    std::vector<double> dl_pure_e2e_lat_us;
    std::vector<double> sdio_cfm_e2e_lat_us;

    std::map<std::pair<uint32_t, uint32_t>, std::pair<bool, uint32_t>> owner_expected_frames;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner_parsed_frames;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner_comp_count;

    const sc_core::sc_signal<bool>* sig_irq1_dma1 = nullptr;

    SC_HAS_PROCESS(FwSdioReplayHost);

    FwSdioReplayHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref,
                     SimpleMemTlm& sram_ref, HyperRamTlm& hyperram_ref, SdioScenario& sc_ref,
                     N22TimingCounters& counters, double cyc_ns,
                     rv32::ISS& cpu_ref, std::string irq_m, double t_us,
                     uint32_t bg_c, RndisDtdHook& hook_ref,
                     const sc_core::sc_signal<bool>* dma1_irq_sig = nullptr)
        : sc_core::sc_module(name), dlm(dlm_ref), sram(sram_ref), hyperram(hyperram_ref), sc(sc_ref),
          stats(counters), period_ns(cyc_ns), cpu(cpu_ref), irq_mode(std::move(irq_m)),
          tick_us(t_us), bg_cycles(bg_c), dtd_hook(hook_ref),
          sdio_free_credits(sc_ref.sdio_init_credits),
          min_sdio_free_credits(sc_ref.sdio_init_credits),
          sig_irq1_dma1(dma1_irq_sig) {
        n45_next_flow_idx = sc_ref.punt_install_base_idx;
        owner_in_use.fill(false);
        owner_parse_done.fill(false);
        dl_slot_gen_host.fill(0U);
        owner_gen.fill(0U);
        tx_slot_in_use_host.fill(false);
        SC_THREAD(boot_thread);
        SC_THREAD(ul_usb_feeder_thread);
        SC_THREAD(ul_sdio_feeder_thread);
        SC_THREAD(ul_l3_feeder_thread);
        SC_THREAD(dl_feeder_thread);
        SC_THREAD(reaper_thread);
        SC_THREAD(usb_tx_bus_thread);
        SC_THREAD(sdio_tx_bus_thread);
        SC_THREAD(sdio_cfm_thread);
        SC_THREAD(n45_punt_consumer_thread);
        if (!sc.ctrl_events.empty()) {
            SC_THREAD(ctrl_plane_thread);
        }
        if (tick_us > 0.0 && irq_mode == "irq") {
            SC_THREAD(tick_irq_thread);
        }
        if (sig_irq1_dma1 != nullptr) {
            SC_METHOD(cmdq_irq_method);
            sensitive << *sig_irq1_dma1;
            dont_initialize();
        }
    }

    void cmdq_irq_method() {
        if (sig_irq1_dma1 != nullptr && sig_irq1_dma1->read()) {
            trigger_mei_doorbell();
        }
    }

    void note_activity(double ts_us) {
        if (!have_first_activity) {
            have_first_activity = true;
            first_activity_us = ts_us;
        }
    }

    void trigger_mei_doorbell() {
        if (irq_mode != "poll") {
            cpu.trigger_external_interrupt(MachineMode);
        }
    }

    void release_tx_slot_to_fw(uint32_t tslot) {
        if (tslot >= SDI1_AGG_OWNER_COUNT || !tx_slot_in_use_host[tslot]) {
            tx_slot_err = true;
            return;
        }
        tx_slot_in_use_host[tslot] = false;
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        uint32_t ridx = ctrl->tx_slot_rel_prod & SDI1_TX_SLOT_REL_RING_MASK;
        ctrl->tx_slot_rel_ring[ridx] = tslot;
        ctrl->tx_slot_rel_prod = ctrl->tx_slot_rel_prod + 1U;
        trigger_mei_doorbell();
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

    void set_active_internal(bool on, sc_core::sc_time ts) {
        if (on && !is_active) {
            is_active = true;
            active_enter_ts = ts;
            phase = Phase::SCHED;
            phase_ts = ts;
            note_activity(ts.to_seconds() * 1e6);
        } else if (!on && is_active) {
            flush_phase(ts);
            total_active_ns += (ts > active_enter_ts) ? (ts - active_enter_ts).to_seconds() * 1e9 : 0.0;
            last_active_exit_us = ts.to_seconds() * 1e6;
            if (!sim_done) last_work_active_exit_us = last_active_exit_us;
            is_active = false;
            phase = Phase::IDLE;
        }
    }

    void handle_active_flag(uint32_t flag, sc_core::sc_time ts) {
        if (!boot_done) return;
        fw_active_requested = (flag != 0U);
        if (flag != 0U) {
            set_active_internal(true, ts);
        } else if (trap_stack.empty() || !trap_stack.back().in_hw_isr) {
            set_active_internal(false, ts);
        }
    }

    void handle_phase_hook(uint32_t val, sc_core::sc_time ts) {
        if (!boot_done) return;
        if (val == SDI1_PHASE_CREDIT_WAIT) {
            if (!in_fw_credit_wait) {
                in_fw_credit_wait = true;
                fw_credit_wait_start = ts;
                sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
            }
            return;
        }
        if (val == SDI1_PHASE_CREDIT_DONE) {
            if (in_fw_credit_wait) {
                fw_sdio_credit_wait_us += (ts - fw_credit_wait_start).to_seconds() * 1e6;
                in_fw_credit_wait = false;
            }
            return;
        }
        if (val == SDI1_PHASE_TAIL_ENTER) {
            /* End pure hardware-ISR billing before QK/SRP tail task dispatch */
            if (!trap_stack.empty() && trap_stack.back().in_hw_isr) {
                const uint64_t now_cyc = cpu._compute_and_get_current_cycles();
                if (now_cyc >= trap_stack.back().isr_start_cyc) {
                    total_isr_mcycle += (now_cyc - trap_stack.back().isr_start_cyc);
                }
                trap_stack.back().in_hw_isr = false;
                if (is_active) {
                    flush_phase(ts);
                    phase = Phase::SCHED;
                    phase_ts = ts;
                }
            }
            return;
        }
        if (!is_active) return;
        flush_phase(ts);
        if (val == SDI1_PHASE_UNWRAP)     phase = Phase::UNWRAP;
        else if (val == SDI1_PHASE_NAT)   phase = Phase::NAT;
        else if (val == SDI1_PHASE_ENCAP) phase = Phase::ENCAP;
        else if (val == SDI1_PHASE_DMA)   phase = Phase::DMA;
        else                              phase = Phase::SCHED;
    }

    void handle_trap_enter(sc_core::sc_time ts) {
        if (!boot_done) return;
        TrapFrame f;
        f.woke_from_idle = !is_active;
        f.saved_phase    = is_active ? phase : Phase::IDLE;
        f.isr_start_cyc  = cpu._compute_and_get_current_cycles();
        f.in_hw_isr      = true;
        trap_stack.push_back(f);
        if (!is_active) {
            set_active_internal(true, ts);
        } else {
            flush_phase(ts);
        }
        phase = Phase::ISR;
        phase_ts = ts;
    }

    void handle_trap_exit(sc_core::sc_time ts) {
        if (!boot_done || trap_stack.empty()) return;
        TrapFrame f = trap_stack.back();
        trap_stack.pop_back();
        if (f.in_hw_isr) {
            const uint64_t now_cyc = cpu._compute_and_get_current_cycles();
            if (now_cyc >= f.isr_start_cyc) total_isr_mcycle += (now_cyc - f.isr_start_cyc);
        }
        if (is_active) flush_phase(ts);
        if (f.woke_from_idle && !fw_active_requested) {
            set_active_internal(false, ts);
        } else if (is_active) {
            phase = (f.saved_phase != Phase::IDLE) ? f.saved_phase : Phase::SCHED;
            phase_ts = ts;
        }
    }

    void on_dtd_retired(uint32_t pkt_idx, const std::vector<uint8_t>& l3) {
        dtd_l3_hex_by_frame[pkt_idx] = bytes_to_hex(l3.data(), l3.size());
        ul_l3_bytes_total += l3.size();
        auto pit = ul_frame_src_port.find(pkt_idx);
        if (pit != ul_frame_src_port.end()) {
            if (pit->second == DP_PORT_USB_RNDIS) ul_usb_l3_bytes += l3.size();
            else if (pit->second == DP_PORT_SDIO_WIFI) ul_sdio_l3_bytes += l3.size();
        }
        ++ul_fwd_frames;
        const double abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
        if (abs_us > last_egress_us) last_egress_us = abs_us;
        const double rel_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
        auto oit = frame_orig_arrival_us.find(pkt_idx);
        if (oit != frame_orig_arrival_us.end()) {
            ul_e2e_lat_us.push_back(std::max(0.0, rel_us - oit->second));
        }
        if (irq_mode != "poll") {
            if (!sc.coalesce_dtd_irq || !is_active) {
                cpu.trigger_external_interrupt(MachineMode);
            }
        }
    }

    void push_ctrl_inv(volatile n22_sdio_ctrl_t* ctrl, uint32_t op, uint32_t arg0, uint32_t arg1) {
        while ((ctrl->ctrl_inv_prod - ctrl->ctrl_inv_cons) >= SDI1_CTRL_INV_RING_SIZE) {
            wait(1.0, sc_core::SC_US);
        }
        const uint32_t idx = ctrl->ctrl_inv_prod & SDI1_CTRL_INV_RING_MASK;
        ctrl->ctrl_inv_ring[idx].op   = op;
        ctrl->ctrl_inv_ring[idx].arg0 = arg0;
        ctrl->ctrl_inv_ring[idx].arg1 = arg1;
        ctrl->ctrl_inv_ring[idx].seq  = ctrl->ctrl_inv_prod + 1U;
        ctrl->ctrl_inv_prod = ctrl->ctrl_inv_prod + 1U;
        trigger_mei_doorbell();
    }

    bool install_flow_entry(volatile n22_sdio_ctrl_t* ctrl, uint16_t idx, uint8_t proto,
                            uint8_t cidx, uint8_t cgen, uint8_t pgen,
                            uint32_t lan_ip, uint32_t rem_ip, uint16_t lan_port, uint16_t rem_port) {
        if (idx >= NAT_MAX_FLOWS) return false;
        auto* ul_idx = reinterpret_cast<ul_hash_bucket_t*>(sram.raw_ptr() + SRAM_UL_IDX_OFFSET);
        auto* hot    = reinterpret_cast<nat_hot_entry_t*>(hyperram.raw_ptr());

        const uint32_t h1 = rnd1_hash_tuple(lan_ip, rem_ip, lan_port, rem_port, proto, 2166136261U);
        const uint32_t h2 = rnd1_hash_tuple(lan_ip, rem_ip, lan_port, rem_port, proto, 0x9E3779B9U);
        const uint32_t b1 = h1 & 0xFFFU;
        const uint32_t b2 = h2 & 0xFFFU;
        const uint16_t tag16 = uint16_t((h1 >> 16) ^ (h1 & 0xFFFFU));

        /* Idempotency guard: if this exact idx+tuple is already live in hot[], avoid duplicate UL index insertion */
        if ((hot[idx].flags & NAT_FLAG_VALID) != 0U &&
            hot[idx].ul_hash_key == h1 &&
            hot[idx].client_idx == cidx &&
            hot[idx].client_gen == cgen &&
            hot[idx].port_gen == pgen &&
            hot[idx].lan_port == lan_port &&
            hot[idx].remote_port == rem_port &&
            hot[idx].remote_ip == rem_ip) {
            return false;
        }

        /* Check if idx is already linked in b1/b2 so we never create a self-loop in an overflow chain */
        auto is_idx_linked = [&](uint32_t b) -> bool {
            for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS; ++w) {
                uint32_t sv = ul_idx[b].way[w];
                if (!nat_ul_slot_is_valid(sv)) continue;
                uint16_t cur = nat_ul_slot_idx(sv);
                for (uint32_t hops = 0U; cur != 0xFFFFU && hops < 16U; ++hops) {
                    if (cur == idx) return true;
                    cur = hot[cur].next_idx;
                }
            }
            return false;
        };
        const bool already_linked = is_idx_linked(b1) || (b2 != b1 && is_idx_linked(b2));

        hot[idx].flags       = uint8_t(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (proto << NAT_FLAG_PROTO_SHIFT));
        hot[idx].client_idx  = cidx;
        hot[idx].client_gen  = cgen;
        hot[idx].port_gen    = pgen;
        hot[idx].lan_port    = lan_port;
        hot[idx].remote_port = rem_port;
        hot[idx].remote_ip   = rem_ip;
        hot[idx].ul_hash_key = h1;
        if (!already_linked) {
            hot[idx].next_idx = 0xFFFFU;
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
        push_ctrl_inv(ctrl, SDI1_INV_OP_FLOW_ENTRY, uint32_t(idx), 0U);
        return true;
    }

    void ctrl_plane_thread() {
        wait(fw_booted_ev);
        auto* ctrl    = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        auto* clients = reinterpret_cast<nat_client_entry_t*>(sram.raw_ptr() + SRAM_CLIENT_OFFSET);
        auto* srules  = reinterpret_cast<nat_static_rule_t*>(sram.raw_ptr() + SRAM_STATIC_OFFSET);
        auto* ul_idx  = reinterpret_cast<ul_hash_bucket_t*>(sram.raw_ptr() + SRAM_UL_IDX_OFFSET);
        auto* hot     = reinterpret_cast<nat_hot_entry_t*>(hyperram.raw_ptr());

        for (const auto& ev : sc.ctrl_events) {
            sc_core::sc_time target = epoch + sc_core::sc_time(ev.time_us, sc_core::SC_US);
            if (target > sc_core::sc_time_stamp()) wait(target - sc_core::sc_time_stamp());

            const auto& p = ev.payload;
            if (ev.type == "flow_add") {
                const auto& f     = p.contains("flow") ? p["flow"] : p;
                uint16_t idx      = uint16_t(f.value("idx", 0U));
                uint8_t  proto    = uint8_t(f.value("proto", uint32_t(NAT_PROTO_TCP)));
                uint8_t  cidx     = uint8_t(f.value("client_idx", 0U));
                uint8_t  cgen     = uint8_t(f.value("client_gen", 1U));
                uint8_t  pgen     = uint8_t(f.value("port_gen", 0U));
                uint32_t lan_ip   = f.value("lan_ip", 0U);
                uint32_t rem_ip   = f.value("remote_ip", 0U);
                uint16_t lan_port = uint16_t(f.value("lan_port", 0U));
                uint16_t rem_port = uint16_t(f.value("remote_port", 0U));
                install_flow_entry(ctrl, idx, proto, cidx, cgen, pgen, lan_ip, rem_ip, lan_port, rem_port);
            } else if (ev.type == "flow_evict") {
                uint16_t idx = uint16_t(p.value("idx", 0U));
                uint32_t h1  = hot[idx].ul_hash_key;
                uint32_t b1  = h1 & 0xFFFU;
                uint32_t lan_ip_ev = p.contains("lan_ip")
                    ? p.value("lan_ip", 0U)
                    : clients[hot[idx].client_idx & 0x0FU].lan_ip;
                uint32_t rem_ip_ev = p.contains("remote_ip") ? p.value("remote_ip", 0U) : hot[idx].remote_ip;
                uint16_t lport_ev  = p.contains("lan_port") ? uint16_t(p.value("lan_port", 0U)) : hot[idx].lan_port;
                uint16_t rport_ev  = p.contains("remote_port") ? uint16_t(p.value("remote_port", 0U)) : hot[idx].remote_port;
                uint8_t  proto_ev  = p.contains("proto")
                    ? uint8_t(p.value("proto", uint32_t(NAT_PROTO_TCP)))
                    : uint8_t((hot[idx].flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT);
                uint32_t h2 = rnd1_hash_tuple(lan_ip_ev, rem_ip_ev, lport_ev, rport_ev, proto_ev, 0x9E3779B9U);
                uint32_t b2 = h2 & 0xFFFU;

                auto unlink_bucket = [&](uint32_t b) {
                    for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS; ++w) {
                        uint32_t sv = ul_idx[b].way[w];
                        if (!nat_ul_slot_is_valid(sv)) continue;
                        uint16_t head_i = nat_ul_slot_idx(sv);
                        if (head_i == idx) {
                            uint16_t nxt = hot[idx].next_idx;
                            if (nxt != 0xFFFFU) {
                                uint32_t nh1 = hot[nxt].ul_hash_key;
                                uint16_t ntag16 = uint16_t((nh1 >> 16) ^ (nh1 & 0xFFFFU));
                                uint8_t nflags = UL_SLOT_FLAG_VALID |
                                                 ((hot[nxt].next_idx != 0xFFFFU) ? UL_SLOT_FLAG_OVERFLOW : 0U);
                                ul_idx[b].way[w] = nat_ul_slot_pack(ntag16, nxt, nflags);
                            } else {
                                ul_idx[b].way[w] = 0U;
                            }
                        } else if (nat_ul_slot_has_overflow(sv)) {
                            uint16_t prev = head_i;
                            for (uint32_t hops = 0U; prev != 0xFFFFU && hops < 16U; ++hops) {
                                uint16_t nxt = hot[prev].next_idx;
                                if (nxt == idx) {
                                    hot[prev].next_idx = hot[idx].next_idx;
                                    if (prev == head_i && hot[prev].next_idx == 0xFFFFU) {
                                        uint32_t ph1 = hot[prev].ul_hash_key;
                                        uint16_t ptag16 = uint16_t((ph1 >> 16) ^ (ph1 & 0xFFFFU));
                                        ul_idx[b].way[w] = nat_ul_slot_pack(ptag16, prev, UL_SLOT_FLAG_VALID);
                                    }
                                    push_ctrl_inv(ctrl, SDI1_INV_OP_FLOW_ENTRY, uint32_t(prev), 0U);
                                    break;
                                }
                                prev = nxt;
                            }
                        }
                    }
                };
                unlink_bucket(b1);
                if (b2 != b1) unlink_bucket(b2);
                hot[idx].flags    = 0U;
                hot[idx].next_idx = 0xFFFFU;
                push_ctrl_inv(ctrl, SDI1_INV_OP_FLOW_ENTRY, uint32_t(idx), 0U);
            } else if (ev.type == "client_update") {
                const auto& c = p.contains("client") ? p["client"] : p;
                uint32_t cidx = c.value("idx", 0U) & 0x0FU;
                if (c.contains("lan_ip"))     clients[cidx].lan_ip     = c.value("lan_ip", 0U);
                if (c.contains("client_gen")) clients[cidx].client_gen = uint8_t(c.value("client_gen", 1U));
                if (c.contains("flags"))      clients[cidx].flags      = uint8_t(c.value("flags", 1U));
                if (c.contains("dst_port"))   clients[cidx].dst_port   = uint8_t(c.value("dst_port", uint32_t(DP_PORT_SDIO_WIFI)));
                push_ctrl_inv(ctrl, SDI1_INV_OP_CLIENT_LEASE, cidx, uint32_t(clients[cidx].client_gen));
            } else if (ev.type == "static_update") {
                uint32_t si = 0U;
                std::memset(srules, 0, sizeof(nat_static_rule_t) * NAT_MAX_STATIC_RULES);
                if (p.contains("static_rules")) {
                    for (const auto& r : p["static_rules"]) {
                        if (si >= NAT_MAX_STATIC_RULES) break;
                        srules[si].wan_port   = uint16_t(r.value("wan_port", 0U));
                        srules[si].lan_port   = uint16_t(r.value("lan_port", 0U));
                        srules[si].proto      = uint8_t(r.value("proto", uint32_t(NAT_PROTO_TCP)));
                        const uint8_t cidx    = uint8_t(r.value("client_idx", 0U));
                        srules[si].client_idx = cidx;
                        srules[si].flags      = uint8_t(r.value("flags", 1U));
                        const uint8_t def_gen = clients[cidx & 0x0FU].client_gen;
                        srules[si].client_gen = uint8_t(r.value("client_gen", uint32_t(def_gen)));
                        ++si;
                    }
                }
                const uint32_t new_gen = ctrl->static_rule_gen + 1U;
                ctrl->static_rule_count = si;
                ctrl->static_rule_gen   = new_gen;
                push_ctrl_inv(ctrl, SDI1_INV_OP_STATIC_RULES, si, new_gen);
            } else if (ev.type == "full_cache_inv") {
                push_ctrl_inv(ctrl, SDI1_INV_OP_FULL_CACHE, 0U, 0U);
            }
            ++ctrl_events_applied;
        }
    }

    void n45_punt_consumer_thread() {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        while (!sim_done || ctrl->punt_cons != ctrl->punt_prod) {
            const uint32_t depth = ctrl->punt_prod - ctrl->punt_cons;
            if (depth > 0U) {
                if (depth > n45_punt_peak_depth) n45_punt_peak_depth = depth;
                const uint32_t pidx   = ctrl->punt_cons & SDI1_PUNT_RING_MASK;
                const uint32_t fid    = uint32_t(ctrl->punt_ring[pidx].frame_id);
                const uint32_t is_dl  = uint32_t(ctrl->punt_ring[pidx].is_dl);
                const uint32_t act    = uint32_t(ctrl->punt_ring[pidx].action_code);
                const uint32_t plen   = uint32_t(ctrl->punt_ring[pidx].pkt_len);
                const uint32_t daddr  = uint32_t(ctrl->punt_ring[pidx].ddr_addr);
                const uint32_t oid    = uint32_t(ctrl->punt_ring[pidx].owner_id);
                const uint32_t sid    = uint32_t(ctrl->punt_ring[pidx].slot_id);
                const uint32_t gen    = uint32_t(ctrl->punt_ring[pidx].generation);

                /* Hold dedicated slow-path PUNT slot across full N45 service latency (fast-path slots remain free) */
                if (sc.punt_n45_service_us > 0.0) {
                    wait(sc.punt_n45_service_us, sc_core::SC_US);
                    n45_punt_busy_us += sc.punt_n45_service_us;
                }

                bool valid_desc = (plen > 0U && plen <= SDI1_PUNT_SLOT_BYTES &&
                                   sid == pidx && sid < SDI1_PUNT_SLOT_COUNT &&
                                   ctrl->punt_slot_held[sid] != 0U &&
                                   ctrl->punt_slot_gen[sid] == gen);
                if (valid_desc) {
                    const uint32_t pbase = SDI1_PUNT_POOL_BASE + sid * SDI1_PUNT_SLOT_BYTES;
                    if (daddr != pbase) {
                        valid_desc = false;
                    }
                }

                std::string phex;
                int32_t installed_idx = -1;
                if (!valid_desc) {
                    punt_err = true;
                } else {
                    const uint32_t off = daddr - HYPERRAM_BASE;
                    wait(hyperram.access_dma(true, off, plen, "n45_punt_rd"));
                    const uint8_t* pkt = hyperram.raw_ptr() + off;
                    phex = bytes_to_hex(pkt, plen);

                    /* V0.9.6 Batch 2: Event-driven first-packet PUNT -> N45 conntrack flow_add -> fast-path cutover */
                    if (sc.punt_auto_install && is_dl == 0U &&
                        (act == SDI1_ACT_PUNT_INDEX || act == SDI1_ACT_PUNT_TCP_CTRL ||
                         act == SDI1_ACT_PUNT_ENTRY || act == SDI1_ACT_PUNT_CLIENT_GEN) &&
                        plen >= 28U && ((pkt[0] >> 4) == 4U)) {
                        const uint32_t ihl = uint32_t(pkt[0] & 0x0FU) * 4U;
                        const uint8_t ip_ttl = pkt[8];
                        const uint8_t ip_proto = pkt[9];
                        if (ihl >= 20U && plen >= ihl + 8U && ip_ttl > 1U &&
                            (ip_proto == 6U || ip_proto == 17U)) {
                            const uint8_t nat_proto = (ip_proto == 6U) ? uint8_t(NAT_PROTO_TCP) : uint8_t(NAT_PROTO_UDP);
                            const uint32_t src_ip = (uint32_t(pkt[12]) << 24) | (uint32_t(pkt[13]) << 16) |
                                                    (uint32_t(pkt[14]) << 8)  | uint32_t(pkt[15]);
                            const uint32_t dst_ip = (uint32_t(pkt[16]) << 24) | (uint32_t(pkt[17]) << 16) |
                                                    (uint32_t(pkt[18]) << 8)  | uint32_t(pkt[19]);
                            const uint16_t src_port = uint16_t((uint16_t(pkt[ihl]) << 8) | pkt[ihl + 1U]);
                            const uint16_t dst_port = uint16_t((uint16_t(pkt[ihl + 2U]) << 8) | pkt[ihl + 3U]);

                            auto* clients = reinterpret_cast<nat_client_entry_t*>(sram.raw_ptr() + SRAM_CLIENT_OFFSET);
                            auto* hot     = reinterpret_cast<nat_hot_entry_t*>(hyperram.raw_ptr());
                            int32_t match_cidx = -1;
                            for (uint32_t ci = 0U; ci < NAT_MAX_CLIENTS; ++ci) {
                                if ((clients[ci].flags & 1U) != 0U && clients[ci].lan_ip == src_ip) {
                                    match_cidx = int32_t(ci);
                                    break;
                                }
                            }
                            if (match_cidx >= 0) {
                                const uint8_t live_cgen = clients[match_cidx].client_gen;
                                const uint32_t exp_h1 = rnd1_hash_tuple(src_ip, dst_ip, src_port, dst_port, nat_proto, 2166136261U);
                                const N45FlowKey fkey{src_ip, dst_ip, src_port, dst_port, nat_proto};
                                auto it = n45_installed_flows.find(fkey);

                                bool slot_valid = false;
                                bool same_tuple = false;
                                bool same_live_flow = false;
                                if (it != n45_installed_flows.end()) {
                                    const nat_hot_entry_t& cur = hot[it->second];
                                    slot_valid = (cur.flags & NAT_FLAG_VALID) != 0U;
                                    const uint8_t cur_proto = uint8_t((cur.flags >> NAT_FLAG_PROTO_SHIFT) & 0x3U);
                                    same_tuple = slot_valid &&
                                                 cur.ul_hash_key == exp_h1 &&
                                                 cur_proto == nat_proto &&
                                                 cur.client_idx == uint8_t(match_cidx) &&
                                                 cur.lan_port == src_port &&
                                                 cur.remote_port == dst_port &&
                                                 cur.remote_ip == dst_ip;
                                    same_live_flow = same_tuple && (cur.client_gen == live_cgen);
                                }

                                if (same_live_flow) {
                                    /* Concurrent duplicate PUNT while this exact flow+lease is already active */
                                    ++n45_flows_dedup;
                                } else {
                                    uint16_t alloc_idx = 0xFFFFU;
                                    if (it != n45_installed_flows.end() && (!slot_valid || same_tuple)) {
                                        /* Re-establishing an evicted flow or refreshing stale client_gen on its original slot */
                                        alloc_idx = it->second;
                                    } else {
                                        /* First install, or original slot was reused by another flow -> allocate a fresh free slot */
                                        for (uint32_t probe = 0U; probe < NAT_MAX_FLOWS; ++probe) {
                                            uint32_t cand = (n45_next_flow_idx + probe) % NAT_MAX_FLOWS;
                                            if ((hot[cand].flags & NAT_FLAG_VALID) == 0U) {
                                                alloc_idx = uint16_t(cand);
                                                n45_next_flow_idx = (cand + 1U) % NAT_MAX_FLOWS;
                                                break;
                                            }
                                        }
                                    }
                                    if (alloc_idx != 0xFFFFU) {
                                        if (install_flow_entry(ctrl, alloc_idx, nat_proto,
                                                               uint8_t(match_cidx), live_cgen, 0U,
                                                               src_ip, dst_ip, src_port, dst_port)) {
                                            n45_installed_flows[fkey] = alloc_idx;
                                            ++n45_flows_installed;
                                            installed_idx = int32_t(alloc_idx);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                punt_packets.push_back({
                    {"frame_id",      fid},
                    {"is_dl",         is_dl},
                    {"action_code",   act},
                    {"pkt_len",       plen},
                    {"ddr_addr",      daddr},
                    {"owner_id",      oid},
                    {"slot_id",       sid},
                    {"generation",    gen},
                    {"installed_idx", installed_idx},
                    {"pkt_hex",       phex}
                });

                /* Release dedicated slow-path PUNT slot ONLY after N45 finishes reading the original packet */
                if (sid < SDI1_PUNT_SLOT_COUNT) {
                    ctrl->punt_slot_held[sid] = 0U;
                }
                ctrl->punt_cons = ctrl->punt_cons + 1U;
                ++n45_punt_consumed;
            } else {
                wait(1.0, sc_core::SC_US);
            }
        }
    }

    void boot_thread() {
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        std::memset(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET, 0, sizeof(n22_sdio_ctrl_t));
        ctrl->wan_ip              = sc.wan_ip;
        ctrl->dtd_depth           = sc.dtd_depth;
        ctrl->static_rule_count   = sc.raw.contains("static_rules") ? uint32_t(sc.raw["static_rules"].size()) : 0U;
        ctrl->static_rule_gen     = 1U;
        ctrl->irq_ctrl_flags      = (irq_mode == "irq") ? 2U : ((irq_mode == "wfi") ? 1U : 0U);
        ctrl->bg_work_cycles      = bg_cycles;
        ctrl->usb_term_policy     = sc.usb_term_policy;
        ctrl->sdio_chip_profile   = sc.sdio_chip_profile;
        ctrl->sdio_max_frames       = sc.sdio_max_frames;
        ctrl->sdio_adma_max_descs   = sc.sdio_adma_max_descs;
        ctrl->sdio_init_credits     = sc.sdio_init_credits;
        ctrl->sdio_reserved_credits = sc.sdio_reserved_credits;
        ctrl->sdio_credits_returned = 0U;
        ctrl->inject_dma2_err_nth   = sc.inject_dma2_err_nth;
        ctrl->dma2_mode             = sc.dma2_mode;
        ctrl->punt_ring_cap         = sc.punt_ring_cap;

        for (uint32_t i = 0; i < SDI1_AGG_OWNER_COUNT; ++i) {
            ctrl->owners[i].owner_id   = i;
            ctrl->owners[i].generation = 0U;
            ctrl->owners[i].base_addr  = SDI1_RX_AGG_POOL_BASE + i * SDI1_AGG_SLOT_BYTES;
            ctrl->owners[i].capacity   = SDI1_AGG_SLOT_BYTES;
            ctrl->owners[i].state      = SDI1_OWNER_FREE;
            ctrl->owners[i].err_offset = 0xFFFFFFFFU;
        }

        dtd_hook.chain_us    = sc.dtd_us;
        dtd_hook.depth       = sc.dtd_depth;
        dtd_hook.pkt_idx_ptr = &ctrl->dtd_doorbell_pkt_idx;
        dtd_hook.retired_ptr = &ctrl->dtd_retired_cnt;
        dtd_hook.on_retired  = [this](uint32_t fid, const std::vector<uint8_t>& l3) {
            this->on_dtd_retired(fid, l3);
        };

        while (ctrl->fw_ready == 0U) {
            wait(1.0, sc_core::SC_US);
            if (sc_core::sc_time_stamp().to_seconds() * 1e6 > 2000.0) {
                std::cerr << "[VP++ SDIO] Timeout waiting for SDI2 fw_ready\n";
                sc_core::sc_stop();
                return;
            }
        }
        if (ctrl->fw_ready != FW_SDIO_READY_MAGIC ||
            ctrl->fw_abi_bytes != uint32_t(sizeof(n22_sdio_ctrl_t))) {
            std::cerr << "[VP++ SDIO] Incompatible firmware ABI: magic=0x" << std::hex
                      << uint32_t(ctrl->fw_ready) << " expected=0x" << FW_SDIO_READY_MAGIC
                      << std::dec << " ctrl_bytes=" << uint32_t(ctrl->fw_abi_bytes)
                      << " expected=" << sizeof(n22_sdio_ctrl_t) << "\n";
            abi_ok = false;
            sc_core::sc_stop();
            return;
        }
        hyperram.reset_stats();
        abi_ok = true;
        boot_done = true;
        epoch = sc_core::sc_time_stamp();
        fw_booted_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void feed_ul_for_port(uint32_t port_filter) {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);

        for (const auto& agg : sc.ul_aggs) {
            if (agg.src_port != port_filter) continue;
            sc_core::sc_time target = epoch + sc_core::sc_time(agg.arrival_us, sc_core::SC_US);
            if (target > sc_core::sc_time_stamp()) wait(target - sc_core::sc_time_stamp());
            note_activity(sc_core::sc_time_stamp().to_seconds() * 1e6);

            std::vector<uint8_t> wire_buf = agg.wire_bytes;
            const size_t orig_wire_size = wire_buf.size();
            double pb_extra_ctrl_us = 0.0;
            /* V0.9.5.3 Patch 2 (P0 + P1-1): Walk SDIO RX aggregate by declared member lengths
             * to locate exact valid_end before inserting 0x12 confirm + terminator + block pad. */
            if (agg.src_port == DP_PORT_SDIO_WIFI &&
                sc.sdio_cfm_mode == "rx_0x12" && sc.sdio_rx_0x12_inject &&
                (sc.sdio_cfm_policy == "piggyback" || sc.sdio_cfm_policy == "piggyback_hybrid")) {
                if (sdio_bus.busy) {
                    const sc_core::sc_time wt0 = sc_core::sc_time_stamp();
                    ++sdio_bus.wait_count;
                    while (sdio_bus.busy) sc_core::wait(sdio_bus.free_ev);
                    sdio_bus.total_wait_us += (sc_core::sc_time_stamp() - wt0).to_seconds() * 1e6;
                }
                promote_due_cfms();
                if (!ready_cfm_hostids.empty()) {
                    size_t c = 0U;
                    size_t valid_end = 0U;
                    bool had_term = false;
                    bool parse_ok = true;
                    while (c < wire_buf.size()) {
                        const size_t R = wire_buf.size() - c;
                        if (R < 4U) { parse_ok = false; break; }
                        const uint16_t n = uint16_t(wire_buf[c]) | (uint16_t(wire_buf[c + 1U]) << 8);
                        const uint8_t btype = uint8_t(wire_buf[c + 2U] & 0x7FU);
                        if (n == 0U) {
                            valid_end = c;
                            had_term = true;
                            break;
                        }
                        size_t h = 0U;
                        if (btype == 0x00U) h = 60U;
                        else if (btype == 0x11U || btype == 0x12U || btype == 0x13U) h = 4U;
                        else { parse_ok = false; break; }
                        const size_t step = (h + size_t(n) + 3U) & ~size_t(3U);
                        if (R < h || size_t(n) > (R - h) || step > R) { parse_ok = false; break; }
                        c += step;
                        valid_end = c;
                    }
                    if (parse_ok) {
                        const bool was_block_padded = (had_term && orig_wire_size > valid_end + 4U && (orig_wire_size & 511U) == 0U);
                        std::vector<uint8_t> candidate(wire_buf.begin(), wire_buf.begin() + ptrdiff_t(valid_end));
                        size_t taken = 0U;
                        uint32_t added_msgs = 0U;
                        while (taken < ready_cfm_hostids.size()) {
                            const size_t rem = ready_cfm_hostids.size() - taken;
                            const size_t chunk = std::min<size_t>(rem, SDI1_CFM_MSG_MAX_HOSTIDS);
                            const size_t need_bytes = 4U + chunk * 4U;
                            if (candidate.size() + need_bytes + 4U > SDI1_AGG_SLOT_BYTES) break;
                            const uint16_t body_len = uint16_t(chunk * 4U);
                            candidate.push_back(uint8_t(body_len & 0xFFU));
                            candidate.push_back(uint8_t((body_len >> 8) & 0xFFU));
                            candidate.push_back(0x12U);
                            candidate.push_back(0x00U);
                            for (size_t k = 0; k < chunk; ++k) {
                                const uint32_t h = ready_cfm_hostids[taken + k];
                                candidate.push_back(uint8_t(h & 0xFFU));
                                candidate.push_back(uint8_t((h >> 8) & 0xFFU));
                                candidate.push_back(uint8_t((h >> 16) & 0xFFU));
                                candidate.push_back(uint8_t((h >> 24) & 0xFFU));
                            }
                            ++added_msgs;
                            taken += chunk;
                        }
                        if (taken > 0U) {
                            /* Append fresh 4-byte zero terminator and preserve 512 B block pad if input was block-padded */
                            for (int z = 0; z < 4; ++z) candidate.push_back(0x00U);
                            if (was_block_padded) {
                                const size_t padded_sz = (candidate.size() + 511U) & ~size_t(511U);
                                if (padded_sz <= SDI1_AGG_SLOT_BYTES) {
                                    candidate.resize(padded_sz, 0x00U);
                                }
                            }
                            const uint32_t orig_bus_b = (uint32_t(orig_wire_size) + 511U) & ~511U;
                            const uint32_t orig_n_blk = std::max<uint32_t>(1U, orig_bus_b / 512U);
                            const uint32_t new_bus_b  = (uint32_t(candidate.size()) + 511U) & ~511U;
                            const uint32_t new_n_blk  = std::max<uint32_t>(1U, new_bus_b / 512U);
                            if (new_n_blk > orig_n_blk) {
                                const uint32_t extra_blks = new_n_blk - orig_n_blk;
                                const double extra_data_us = double(extra_blks * 512U) / sc.sdio_rate_mb_s;
                                const double extra_gap_us  = sc.sdio_block_gap_us * double(extra_blks);
                                pb_extra_ctrl_us = extra_data_us + extra_gap_us;
                                sdio_bus.piggyback_extra_blocks  += extra_blks;
                                sdio_bus.piggyback_extra_data_us += extra_data_us;
                                sdio_bus.piggyback_extra_gap_us  += extra_gap_us;
                                sdio_bus.piggyback_extra_us      += pb_extra_ctrl_us;
                            }
                            wire_buf = std::move(candidate);
                            sdio_rx_0x12_injected_msgs += added_msgs;
                            sdio_cfm_piggyback_msgs    += added_msgs;
                            ready_cfm_hostids.erase(ready_cfm_hostids.begin(), ready_cfm_hostids.begin() + ptrdiff_t(taken));
                            if (ready_cfm_hostids.empty()) {
                                ready_cfm_batches = 0U;
                            } else {
                                ready_cfm_oldest_ts = sc_core::sc_time_stamp();
                            }
                        }
                    }
                }
            }

            /* Model half-duplex RX bus transfer before delivering aggregate into HyperRAM */
            if (agg.src_port == DP_PORT_USB_RNDIS) {
                const double dur_us = sc.usb_setup_us + double(wire_buf.size()) / sc.usb_rate_mb_s;
                usb_bus.transfer(dur_us, uint32_t(wire_buf.size()), 1);
                usb_rx_wire_bytes += wire_buf.size();
            } else if (agg.src_port == DP_PORT_SDIO_WIFI) {
                const uint32_t bus_b = (uint32_t(wire_buf.size()) + 511U) & ~511U;
                const uint32_t n_blk = std::max<uint32_t>(1U, bus_b / 512U);
                const double gap_us  = sc.sdio_block_gap_us * double(n_blk > 1U ? (n_blk - 1U) : 0U);
                const double data_us = double(bus_b) / sc.sdio_rate_mb_s;
                sdio_bus.transfer_ex(data_us, sc.sdio_cmd53_us, gap_us,
                                     sc.sdio_chip_sched_us, sc.sdio_turnaround_us,
                                     bus_b, 1, false, pb_extra_ctrl_us);
                sdio_rx_valid_bytes += wire_buf.size();
                sdio_rx_bus_bytes   += bus_b;
            }

            if (wire_buf.size() > SDI1_AGG_SLOT_BYTES) {
                buf_overflow_err = true;
                return;
            }

            uint32_t oid = 0xFFFFFFFFU;
            bool waited_ul = false;
            const sc_core::sc_time w_start = sc_core::sc_time_stamp();
            while (oid == 0xFFFFFFFFU) {
                for (uint32_t i = 0; i < SDI1_AGG_OWNER_COUNT; ++i) {
                    if (!owner_in_use[i] &&
                        (uint32_t)(ctrl->ul_agg_prod - ctrl->ul_agg_cons) < SDI1_AGG_OWNER_COUNT) {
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
            owner_parse_done[oid] = false;
            owner_gen[oid] += 1U;
            --free_owners;
            if (free_owners < min_free_owners) min_free_owners = free_owners;
            const uint32_t used_owners = SDI1_AGG_OWNER_COUNT - free_owners;
            if (used_owners > peak_ul_owners) peak_ul_owners = used_owners;
            owner_expected_frames[{oid, owner_gen[oid]}] = {agg.has_expected_frames, agg.expected_frames};

            const size_t n_arr = std::max<size_t>(agg.expected_frames, agg.frame_arrivals_us.size());
            for (size_t fi = 0; fi < n_arr; ++fi) {
                const uint32_t fid_i = agg.first_frame_id + uint32_t(fi);
                const double orig_t = (fi < agg.frame_arrivals_us.size()) ? agg.frame_arrivals_us[fi] : agg.arrival_us;
                frame_orig_arrival_us[fid_i] = orig_t;
                ul_frame_src_port[fid_i] = agg.src_port;
            }

            const uint32_t base = SDI1_RX_AGG_POOL_BASE + oid * SDI1_AGG_SLOT_BYTES;
            std::memcpy(hyperram.raw_ptr() + (base - HYPERRAM_BASE),
                        wire_buf.data(), wire_buf.size());
            const char* mtag = (agg.src_port == DP_PORT_USB_RNDIS) ? "usb_rx"
                             : (agg.src_port == DP_PORT_SDIO_WIFI) ? "sdio_rx" : "l3_rx";
            wait(hyperram.access_dma(false, base - HYPERRAM_BASE, uint32_t(wire_buf.size()), mtag));

            ctrl->owners[oid].generation    = owner_gen[oid];
            ctrl->owners[oid].valid_bytes   = uint32_t(wire_buf.size());
            ctrl->owners[oid].rx_time_us    = uint32_t(sc_core::sc_time_stamp().to_seconds() * 1e6);
            ctrl->owners[oid].refs          = 1U;
            ctrl->owners[oid].state         = SDI1_OWNER_ACTIVE;
            ctrl->owners[oid].frames_parsed = 0U;
            ctrl->owners[oid].err_offset    = 0xFFFFFFFFU;
            ctrl->owners[oid].src_port      = agg.src_port;
            ctrl->owners[oid].punt_enq_cnt  = 0U;
            ctrl->owners[oid].punt_rel_cnt  = 0U;

            uint32_t uidx = ctrl->ul_agg_prod & SDI1_AGG_OWNER_MASK;
            ctrl->ul_agg_ring[uidx].owner_id       = oid;
            ctrl->ul_agg_ring[uidx].generation     = owner_gen[oid];
            ctrl->ul_agg_ring[uidx].valid_bytes    = uint32_t(wire_buf.size());
            ctrl->ul_agg_ring[uidx].first_frame_id = agg.first_frame_id;
            ctrl->ul_agg_ring[uidx].arrival_us_lo  = uint32_t(agg.arrival_us);
            ctrl->ul_agg_ring[uidx].now_tick       = agg.now_tick;
            ctrl->ul_agg_ring[uidx].batch_id       = agg.batch_id;
            ctrl->ul_agg_ring[uidx].src_port       = agg.src_port;
            ctrl->ul_agg_prod = ctrl->ul_agg_prod + 1U;

            trigger_mei_doorbell();
        }
        if (port_filter == DP_PORT_SDIO_WIFI) {
            ul_sdio_feeder_done = true;
            sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
        }
    }

    void ul_usb_feeder_thread()  { feed_ul_for_port(DP_PORT_USB_RNDIS); }
    void ul_sdio_feeder_thread() { feed_ul_for_port(DP_PORT_SDIO_WIFI); }
    void ul_l3_feeder_thread()   { feed_ul_for_port(DP_PORT_CELL_DTD); }

    void dl_feeder_thread() {
        wait(fw_booted_ev);
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        uint32_t slot_cursor = 0U;

        for (const auto& batch : sc.dl_batches) {
            sc_core::sc_time target = epoch + sc_core::sc_time(batch.arrival_us, sc_core::SC_US);
            if (target > sc_core::sc_time_stamp()) wait(target - sc_core::sc_time_stamp());
            note_activity(sc_core::sc_time_stamp().to_seconds() * 1e6);

            const uint32_t need_slots = uint32_t(batch.l3_packets.size());
            if (need_slots > SDI1_DL_SLOT_COUNT) {
                buf_overflow_err = true;
                return;
            }
            bool waited_dl = false;
            const sc_core::sc_time dl_w_start = sc_core::sc_time_stamp();
            while ((uint32_t)(ctrl->dl_batch_prod - ctrl->dl_batch_cons) >= SDI1_DL_BATCH_RING_SIZE ||
                   ((uint32_t)(slot_cursor - ctrl->fw_dl_frames_consumed) + need_slots) > SDI1_DL_SLOT_COUNT) {
                if (!waited_dl) { ++dl_backpressure_count; waited_dl = true; }
                wait(0.2, sc_core::SC_US);
            }
            if (waited_dl) {
                dl_slot_wait_us += (sc_core::sc_time_stamp() - dl_w_start).to_seconds() * 1e6;
            }

            uint32_t first_slot = slot_cursor & SDI1_DL_SLOT_MASK;
            uint32_t fi = 0U;
            for (const auto& l3 : batch.l3_packets) {
                if (l3.size() > SDI1_DL_SLOT_BYTES) {
                    buf_overflow_err = true;
                    return;
                }
                uint32_t slot = slot_cursor & SDI1_DL_SLOT_MASK;
                uint32_t addr = SDI1_DL_RX_POOL_BASE + slot * SDI1_DL_SLOT_BYTES;
                std::memcpy(hyperram.raw_ptr() + (addr - HYPERRAM_BASE), l3.data(), l3.size());
                wait(hyperram.access_dma(false, addr - HYPERRAM_BASE, uint32_t(l3.size()), "cell_dl_rx"));
                ctrl->dl_slot_lens[slot] = uint16_t(l3.size());
                dl_slot_gen_host[slot] += 1U;
                ctrl->dl_slot_gen[slot]  = dl_slot_gen_host[slot];
                dl_in_l3_bytes_total += l3.size();
                const uint32_t fid_i = batch.first_frame_id + fi;
                const double orig_t = (fi < batch.frame_arrivals_us.size()) ? batch.frame_arrivals_us[fi] : batch.arrival_us;
                frame_orig_arrival_us[fid_i] = orig_t;
                ++slot_cursor;
                ++fi;
            }
            const uint32_t used_dl = (uint32_t)(slot_cursor - ctrl->fw_dl_frames_consumed);
            if (used_dl > peak_dl_slots) peak_dl_slots = used_dl;

            uint32_t bidx = ctrl->dl_batch_prod & SDI1_DL_BATCH_RING_MASK;
            ctrl->dl_batch_ring[bidx].first_slot     = first_slot;
            ctrl->dl_batch_ring[bidx].frame_count    = uint32_t(batch.l3_packets.size());
            ctrl->dl_batch_ring[bidx].first_frame_id = batch.first_frame_id;
            ctrl->dl_batch_ring[bidx].arrival_us_lo  = uint32_t(batch.arrival_us);
            ctrl->dl_batch_ring[bidx].now_tick       = batch.now_tick;
            ctrl->dl_batch_ring[bidx].batch_id       = batch.batch_id;
            ctrl->dl_batch_prod = ctrl->dl_batch_prod + 1U;

            trigger_mei_doorbell();
        }
        dl_feeder_done = true;
        sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void usb_tx_bus_thread() {
        wait(fw_booted_ev);
        while (!sim_done || !usb_tx_queue.empty()) {
            if (usb_tx_queue.empty()) {
                wait(usb_tx_ev);
                continue;
            }
            SdioTxBusJob job = std::move(usb_tx_queue.front());
            usb_tx_queue.pop_front();

            const uint32_t tbase = SDI1_TX_AGG_POOL_BASE + (job.tx_slot & SDI1_AGG_OWNER_MASK) * SDI1_AGG_SLOT_BYTES;
            const uint32_t safe_bytes = std::min<uint32_t>(job.bus_bytes, SDI1_AGG_SLOT_BYTES);
            if (job.tx_comp_idx < tx_completions.size()) {
                tx_completions[job.tx_comp_idx]["t_bus_start_us"] = sc_core::sc_time_stamp().to_seconds() * 1e6;
            }
            wait(hyperram.access_dma(true, tbase - HYPERRAM_BASE, safe_bytes, "usb_tx"));

            const double dur_us = sc.usb_setup_us + double(job.bus_bytes) / sc.usb_rate_mb_s;
            usb_bus.transfer(dur_us, job.bus_bytes, 2);

            /* Capture wire_hex AFTER bus transfer completes, proving slot was not overwritten in flight */
            const uint8_t* ptr = hyperram.raw_ptr() + (tbase - HYPERRAM_BASE);
            if (job.tx_comp_idx < tx_completions.size()) {
                tx_completions[job.tx_comp_idx]["wire_hex"] = bytes_to_hex(ptr, safe_bytes);
                tx_completions[job.tx_comp_idx]["t_egress_done_us"] = sc_core::sc_time_stamp().to_seconds() * 1e6;
            }
            release_tx_slot_to_fw(job.tx_slot);

            usb_tx_wire_bytes      += job.bus_bytes;
            egress_dl_usb_l3_bytes += job.l3_bytes;
            const double abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
            if (abs_us > last_egress_us) last_egress_us = abs_us;
            const double rel_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
            for (uint32_t fid : job.frame_ids) {
                if (resume_profiler) resume_profiler->on_wire_done(fid, "usb", abs_us * 1e3);
                auto oit = frame_orig_arrival_us.find(fid);
                if (oit != frame_orig_arrival_us.end()) {
                    const double lat = std::max(0.0, rel_us - oit->second);
                    dl_usb_e2e_lat_us.push_back(lat);
                    dl_e2e_lat_us.push_back(lat);
                }
            }
        }
    }

    void sdio_tx_bus_thread() {
        wait(fw_booted_ev);
        while (!sim_done || !sdio_tx_queue.empty()) {
            if (sdio_tx_queue.empty()) {
                wait(sdio_tx_ev);
                continue;
            }
            SdioTxBusJob job = std::move(sdio_tx_queue.front());
            sdio_tx_queue.pop_front();

            /* Strict TX credit check (never clamp need to avail_cap) */
            const uint32_t need = std::max<uint32_t>(1U, job.frame_count);
            const uint32_t avail_cap = (sc.sdio_init_credits > sc.sdio_reserved_credits)
                ? (sc.sdio_init_credits - sc.sdio_reserved_credits) : 0U;
            uint32_t charged = need;

            if (need > avail_cap) {
                /* Firmware exceeded usable TX credits: record violation immediately */
                ++sdio_credit_underflows;
                charged = 0U;
            } else {
                if (sdio_free_credits < sc.sdio_reserved_credits + need) {
                    ++sdio_credit_backpressure_count;
                    const sc_core::sc_time cw0 = sc_core::sc_time_stamp();
                    while (sdio_free_credits < sc.sdio_reserved_credits + need) {
                        wait(sdio_credit_ev);
                    }
                    sdio_credit_wait_us += (sc_core::sc_time_stamp() - cw0).to_seconds() * 1e6;
                }
                if (sdio_free_credits < need || (sdio_free_credits - need) < sc.sdio_reserved_credits) {
                    ++sdio_credit_underflows;
                    charged = 0U;
                } else {
                    sdio_free_credits -= need;
                    sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
                }
            }
            if (sdio_free_credits < min_sdio_free_credits) min_sdio_free_credits = sdio_free_credits;
            sdio_inflight_frames += job.frame_count;
            if (sdio_inflight_frames > peak_sdio_inflight_frames) peak_sdio_inflight_frames = sdio_inflight_frames;

            /* Stage 2: HyperRAM read + Half-duplex SDIO CMD53 block transfer */
            const uint32_t tbase = SDI1_TX_AGG_POOL_BASE + (job.tx_slot & SDI1_AGG_OWNER_MASK) * SDI1_AGG_SLOT_BYTES;
            const uint32_t safe_bytes = std::min<uint32_t>(job.bus_bytes, SDI1_AGG_SLOT_BYTES);
            if (job.tx_comp_idx < tx_completions.size()) {
                tx_completions[job.tx_comp_idx]["t_bus_start_us"] = sc_core::sc_time_stamp().to_seconds() * 1e6;
            }
            wait(hyperram.access_dma(true, tbase - HYPERRAM_BASE, safe_bytes, "sdio_tx"));

            const uint32_t n_blk = std::max<uint32_t>(1U, job.bus_bytes / 512U);
            const double gap_us  = sc.sdio_block_gap_us * double(n_blk > 1U ? (n_blk - 1U) : 0U);
            const double data_us = double(job.bus_bytes) / sc.sdio_rate_mb_s;
            sdio_bus.transfer_ex(data_us, sc.sdio_cmd53_us, gap_us,
                                 sc.sdio_chip_sched_us, sc.sdio_turnaround_us,
                                 job.bus_bytes, 2, false);

            /* Capture wire_hex and parse exact ADMA HostDesc hostids AFTER CMD53 finishes */
            const uint8_t* ptr = hyperram.raw_ptr() + (tbase - HYPERRAM_BASE);
            std::vector<uint32_t> batch_hostids;
            batch_hostids.reserve(job.frame_count);
            {
                const uint32_t valid_lim = std::min<uint32_t>(job.valid_bytes, safe_bytes);
                uint32_t off = 0U;
                while (off + 36U <= valid_lim) {
                    const uint32_t env_len = uint32_t(ptr[off]) | (uint32_t(ptr[off + 1U]) << 8);
                    const uint32_t member_len = env_len + 4U;
                    if (env_len < 32U || (off + member_len) > valid_lim) {
                        hostid_err = true;
                        break;
                    }
                    const uint32_t hid = uint32_t(ptr[off + 12U]) |
                                         (uint32_t(ptr[off + 13U]) << 8) |
                                         (uint32_t(ptr[off + 14U]) << 16) |
                                         (uint32_t(ptr[off + 15U]) << 24);
                    if (!inflight_hostids.insert(hid).second) {
                        hostid_err = true;
                    }
                    batch_hostids.push_back(hid);
                    off += member_len;
                }
                if (batch_hostids.size() != job.frame_count) {
                    hostid_err = true;
                }
            }
            if (job.tx_comp_idx < tx_completions.size()) {
                tx_completions[job.tx_comp_idx]["wire_hex"] = bytes_to_hex(ptr, safe_bytes);
                tx_completions[job.tx_comp_idx]["hostids"]  = batch_hostids;
                tx_completions[job.tx_comp_idx]["t_egress_done_us"] = sc_core::sc_time_stamp().to_seconds() * 1e6;
            }
            release_tx_slot_to_fw(job.tx_slot);

            ++stage2_cmd53_done_batches;
            stage2_cmd53_done_frames += job.frame_count;
            sdio_tx_valid_bytes      += job.valid_bytes;
            sdio_tx_bus_bytes        += job.bus_bytes;
            egress_dl_sdio_l3_bytes  += job.l3_bytes;

            const double abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
            if (abs_us > last_egress_us) last_egress_us = abs_us;
            const double rel_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
            for (uint32_t fid : job.frame_ids) {
                if (resume_profiler) resume_profiler->on_wire_done(fid, "sdio", abs_us * 1e3);
                auto oit = frame_orig_arrival_us.find(fid);
                if (oit != frame_orig_arrival_us.end()) {
                    const double lat = std::max(0.0, rel_us - oit->second);
                    dl_sdio_e2e_lat_us.push_back(lat);
                    dl_e2e_lat_us.push_back(lat);
                }
            }

            /* Register per-hostid Stage-3 tracking (supports out-of-order RX 0x12 confirms) */
            const uint32_t bseq = cfm_batch_seq_cursor++;
            const double now_sent_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
            if (!batch_hostids.empty()) {
                inflight_batch_remaining[bseq] = uint32_t(batch_hostids.size());
                const uint32_t per_frame_cred = (charged > 0U) ? 1U : 0U;
                for (size_t k = 0; k < batch_hostids.size(); ++k) {
                    const uint32_t hid = batch_hostids[k];
                    const uint32_t fid = (k < job.frame_ids.size()) ? job.frame_ids[k] : 0xFFFFFFFFU;
                    inflight_hostid_map[hid] = InflightHostidInfo{fid, per_frame_cred, bseq, now_sent_us};
                }
            }

            if (sc.sdio_cfm_mode != "rx_0x12" || sc.sdio_rx_0x12_inject) {
                std::vector<uint32_t> kept_hids;
                kept_hids.reserve(batch_hostids.size());
                for (uint32_t hid : batch_hostids) {
                    if (sc.sdio_drop_cfm_hostids.count(hid)) {
                        ++sdio_cfm_dropped_hostids;
                    } else {
                        kept_hids.push_back(hid);
                    }
                }
                if (!kept_hids.empty()) {
                    SdioCfmJob cfm;
                    cfm.due     = sc_core::sc_time_stamp() + sc_core::sc_time(sc.sdio_cfm_us, sc_core::SC_US);
                    cfm.hostids = std::move(kept_hids);
                    sdio_cfm_queue.push_back(std::move(cfm));
                    sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
                }
            }
        }
    }

    uint32_t reclaim_lost_sdio_hostids(const std::vector<uint32_t>& hids) {
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        uint32_t credits_returned = 0U;
        uint32_t reclaimed = 0U;
        for (uint32_t hid : hids) {
            auto it = inflight_hostid_map.find(hid);
            if (it == inflight_hostid_map.end()) continue;
            const InflightHostidInfo info = it->second;
            inflight_hostid_map.erase(it);
            inflight_hostids.erase(hid);
            seen_confirmed_hostids.insert(hid); /* Block any late 0x12 from double-crediting */
            if (sdio_inflight_frames > 0U) --sdio_inflight_frames;
            credits_returned += info.credits;
            auto bit = inflight_batch_remaining.find(info.batch_seq);
            if (bit != inflight_batch_remaining.end() && bit->second > 0U) {
                --bit->second;
                if (bit->second == 0U) {
                    ++stage3_tx_cfm_done_batches;
                    inflight_batch_remaining.erase(bit);
                }
            }
            ++reclaimed;
            ++sdio_cfm_watchdog_reclaims;
        }
        if (credits_returned > 0U) {
            sdio_free_credits += credits_returned;
            if (sdio_free_credits > sc.sdio_init_credits) sdio_free_credits = sc.sdio_init_credits;
            ctrl->sdio_credits_returned = ctrl->sdio_credits_returned + credits_returned;
            trigger_mei_doorbell();
        }
        return reclaimed;
    }

    uint32_t confirm_sdio_hostids(const std::vector<uint32_t>& hids, bool from_rx_msg) {
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
        const double abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
        const double rel_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
        uint32_t matched_frames = 0U;
        uint32_t credits_returned = 0U;

        for (uint32_t hid : hids) {
            if (hid == 0U) {
                ++sdio_cfm_unknown_hostids;
                continue;
            }
            if (seen_confirmed_hostids.count(hid)) {
                ++sdio_cfm_dup_hostids;
                continue;
            }
            auto it = inflight_hostid_map.find(hid);
            if (it == inflight_hostid_map.end()) {
                ++sdio_cfm_unknown_hostids;
                continue;
            }
            const InflightHostidInfo info = it->second;
            inflight_hostid_map.erase(it);
            if (inflight_hostids.erase(hid) != 1U) {
                hostid_err = true;
            }
            seen_confirmed_hostids.insert(hid);
            confirmed_hostids.push_back(hid);

            credits_returned += info.credits;
            ++matched_frames;
            if (sdio_inflight_frames > 0U) --sdio_inflight_frames;
            ++stage3_tx_cfm_done_frames;

            if (info.frame_id != 0xFFFFFFFFU) {
                auto oit = frame_orig_arrival_us.find(info.frame_id);
                if (oit != frame_orig_arrival_us.end()) {
                    sdio_cfm_e2e_lat_us.push_back(std::max(0.0, rel_us - oit->second));
                }
            }
            auto bit = inflight_batch_remaining.find(info.batch_seq);
            if (bit != inflight_batch_remaining.end()) {
                if (bit->second > 1U) {
                    bit->second -= 1U;
                } else {
                    inflight_batch_remaining.erase(bit);
                    ++stage3_tx_cfm_done_batches;
                }
            }
        }

        if (matched_frames > 0U) {
            sdio_free_credits += credits_returned;
            if (from_rx_msg) {
                sdio_rx_0x12_cfm_frames += matched_frames;
            } else {
                ++sdio_timer_cfm_batches;
            }
            if (abs_us > last_cfm_us) last_cfm_us = abs_us;
            ctrl->sdio_credits_returned = ctrl->sdio_credits_returned + matched_frames;
            trigger_mei_doorbell();
            sdio_credit_ev.notify(sc_core::SC_ZERO_TIME);
        }
        return matched_frames;
    }

    void inject_sdio_rx_0x12_aggregate(const std::vector<uint32_t>& hids) {
        if (hids.empty()) return;
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);

        /* Pack into 1 or more 0x12 RX messages (each <= SDI1_CFM_MSG_MAX_HOSTIDS hostids) */
        std::vector<uint8_t> wire;
        size_t pos = 0;
        while (pos < hids.size()) {
            const size_t chunk = std::min<size_t>(hids.size() - pos, SDI1_CFM_MSG_MAX_HOSTIDS);
            const uint16_t body_len = uint16_t(chunk * 4U);
            wire.push_back(uint8_t(body_len & 0xFFU));
            wire.push_back(uint8_t((body_len >> 8) & 0xFFU));
            wire.push_back(0x12U);
            wire.push_back(0x00U);
            for (size_t k = 0; k < chunk; ++k) {
                const uint32_t h = hids[pos + k];
                wire.push_back(uint8_t(h & 0xFFU));
                wire.push_back(uint8_t((h >> 8) & 0xFFU));
                wire.push_back(uint8_t((h >> 16) & 0xFFU));
                wire.push_back(uint8_t((h >> 24) & 0xFFU));
            }
            ++sdio_rx_0x12_injected_msgs;
            ++sdio_cfm_standalone_msgs;
            pos += chunk;
        }
        /* Append 4-byte zero terminator */
        for (int z = 0; z < 4; ++z) wire.push_back(0x00U);

        /* Real half-duplex SDIO RX CMD53 transfer (contends with TX & UL RX) */
        const uint32_t bus_b = (uint32_t(wire.size()) + 511U) & ~511U;
        const uint32_t n_blk = std::max<uint32_t>(1U, bus_b / 512U);
        const double gap_us  = sc.sdio_block_gap_us * double(n_blk > 1U ? (n_blk - 1U) : 0U);
        const double data_us = double(bus_b) / sc.sdio_rate_mb_s;
        sdio_bus.transfer_ex(data_us, sc.sdio_cmd53_us, gap_us,
                             sc.sdio_chip_sched_us, sc.sdio_turnaround_us,
                             bus_b, 1, true);
        sdio_rx_valid_bytes += wire.size();
        sdio_rx_bus_bytes   += bus_b;

        /* Acquire RX owner slot, DMA into HyperRAM, and post to N22 ul_agg_ring */
        uint32_t oid = 0xFFFFFFFFU;
        while (oid == 0xFFFFFFFFU) {
            for (uint32_t i = 0; i < SDI1_AGG_OWNER_COUNT; ++i) {
                if (!owner_in_use[i] &&
                    (uint32_t)(ctrl->ul_agg_prod - ctrl->ul_agg_cons) < SDI1_AGG_OWNER_COUNT) {
                    oid = i;
                    break;
                }
            }
            if (oid == 0xFFFFFFFFU) wait(owner_free_ev);
        }

        owner_in_use[oid] = true;
        owner_parse_done[oid] = false;
        owner_gen[oid] += 1U;
        --free_owners;
        if (free_owners < min_free_owners) min_free_owners = free_owners;
        ++injected_owners_count;
        owner_expected_frames[{oid, owner_gen[oid]}] = {true, 0U};

        const uint32_t base = SDI1_RX_AGG_POOL_BASE + oid * SDI1_AGG_SLOT_BYTES;
        std::memcpy(hyperram.raw_ptr() + (base - HYPERRAM_BASE), wire.data(), wire.size());
        wait(hyperram.access_dma(false, base - HYPERRAM_BASE, uint32_t(wire.size()), "sdio_rx_0x12"));

        ctrl->owners[oid].generation    = owner_gen[oid];
        ctrl->owners[oid].valid_bytes   = uint32_t(wire.size());
        ctrl->owners[oid].rx_time_us    = uint32_t(sc_core::sc_time_stamp().to_seconds() * 1e6);
        ctrl->owners[oid].refs          = 1U;
        ctrl->owners[oid].state         = SDI1_OWNER_ACTIVE;
        ctrl->owners[oid].frames_parsed = 0U;
        ctrl->owners[oid].err_offset    = 0xFFFFFFFFU;
        ctrl->owners[oid].src_port      = DP_PORT_SDIO_WIFI;
        ctrl->owners[oid].punt_enq_cnt  = 0U;
        ctrl->owners[oid].punt_rel_cnt  = 0U;

        uint32_t uidx = ctrl->ul_agg_prod & SDI1_AGG_OWNER_MASK;
        ctrl->ul_agg_ring[uidx].owner_id       = oid;
        ctrl->ul_agg_ring[uidx].generation     = owner_gen[oid];
        ctrl->ul_agg_ring[uidx].valid_bytes    = uint32_t(wire.size());
        ctrl->ul_agg_ring[uidx].first_frame_id = 0x70000000U + injected_owners_count;
        ctrl->ul_agg_ring[uidx].arrival_us_lo  = uint32_t(sc_core::sc_time_stamp().to_seconds() * 1e6);
        ctrl->ul_agg_ring[uidx].now_tick       = 1U;
        ctrl->ul_agg_ring[uidx].batch_id       = 0x70000000U + injected_owners_count;
        ctrl->ul_agg_ring[uidx].src_port       = DP_PORT_SDIO_WIFI;
        ctrl->ul_agg_prod = ctrl->ul_agg_prod + 1U;

        trigger_mei_doorbell();
    }

    void promote_due_cfms() {
        const sc_core::sc_time now = sc_core::sc_time_stamp();
        while (!sdio_cfm_queue.empty() && sdio_cfm_queue.front().due <= now) {
            if (ready_cfm_hostids.empty()) {
                ready_cfm_oldest_ts = now;
            }
            for (uint32_t h : sdio_cfm_queue.front().hostids) {
                ready_cfm_hostids.push_back(h);
            }
            ++ready_cfm_batches;
            sdio_cfm_queue.pop_front();
        }
    }

    void sdio_cfm_thread() {
        wait(fw_booted_ev);
        if (sc.sdio_cfm_mode == "rx_0x12" && !sc.sdio_rx_0x12_inject) {
            /* Strict external RX-driven confirm mode: never auto-confirm on a host timer */
            return;
        }
        if (sc.sdio_cfm_mode != "rx_0x12" || sc.sdio_cfm_policy == "per_batch") {
            while (!sim_done || !sdio_cfm_queue.empty()) {
                if (sdio_cfm_queue.empty()) {
                    wait(sdio_cfm_ev);
                    continue;
                }
                SdioCfmJob cfm = std::move(sdio_cfm_queue.front());
                sdio_cfm_queue.pop_front();
                if (cfm.due > sc_core::sc_time_stamp()) {
                    wait(cfm.due - sc_core::sc_time_stamp());
                }
                if (sc.sdio_cfm_mode == "rx_0x12" && sc.sdio_rx_0x12_inject) {
                    inject_sdio_rx_0x12_aggregate(cfm.hostids);
                } else {
                    confirm_sdio_hostids(cfm.hostids, false);
                }
            }
            return;
        }

        /* V0.9.5.3 Patch 1: coalesced / piggyback / piggyback_hybrid confirm engine */
        const bool is_coalesced = (sc.sdio_cfm_policy == "coalesced");
        const bool is_piggyback = (sc.sdio_cfm_policy == "piggyback");
        const bool is_hybrid    = (sc.sdio_cfm_policy == "piggyback_hybrid");
        const sc_core::sc_time timeout_dt(sc.sdio_cfm_timeout_us, sc_core::SC_US);

        while (!sim_done || !sdio_cfm_queue.empty() || !ready_cfm_hostids.empty()) {
            promote_due_cfms();
            const sc_core::sc_time now = sc_core::sc_time_stamp();

            if (!ready_cfm_hostids.empty()) {
                const bool true_stall  = (sdio_free_credits <= sc.sdio_reserved_credits) ||
                                         (in_fw_credit_wait && sdio_tx_queue.empty() && !sdio_bus.busy);
                const bool zero_usable = true_stall;
                const bool low_credit  = true_stall ||
                                         ((sdio_free_credits <= sc.sdio_reserved_credits + sc.sdio_cfm_low_credit_thresh) &&
                                          (ready_cfm_hostids.size() >= 8U || ul_sdio_feeder_done));
                const bool timeout_en  = (sc.sdio_cfm_timeout_us > 0.0);
                const bool timed_out   = timeout_en && (now >= ready_cfm_oldest_ts + timeout_dt);
                const bool hit_cap     = (ready_cfm_hostids.size() >= SDI1_CFM_MSG_MAX_HOSTIDS);
                const bool hit_batches = (ready_cfm_batches >= std::max<uint32_t>(1U, sc.sdio_cfm_coalesce_batches));
                const bool tx_idle     = sdio_tx_queue.empty() && sdio_cfm_queue.empty();
                const bool dl_tail     = dl_feeder_done && tx_idle;
                const bool ul_tail     = ul_sdio_feeder_done && tx_idle;

                bool do_flush = false;
                if (is_coalesced) {
                    if (zero_usable) { do_flush = true; ++sdio_cfm_emergency_flushes; }
                    else if (hit_batches || hit_cap) { do_flush = true; ++sdio_cfm_coalesce_flushes; }
                    else if (timed_out) { do_flush = true; ++sdio_cfm_timeout_flushes; }
                    else if (dl_tail) { do_flush = true; ++sdio_cfm_tail_flushes; }
                } else if (is_piggyback) {
                    if (zero_usable) { do_flush = true; ++sdio_cfm_emergency_flushes; }
                    else if (hit_cap) { do_flush = true; ++sdio_cfm_coalesce_flushes; }
                    else if (timed_out) { do_flush = true; ++sdio_cfm_timeout_flushes; }
                    else if (ul_tail || dl_tail) { do_flush = true; ++sdio_cfm_tail_flushes; }
                } else if (is_hybrid) {
                    if (low_credit) { do_flush = true; ++sdio_cfm_emergency_flushes; }
                    else if (hit_cap) { do_flush = true; ++sdio_cfm_coalesce_flushes; }
                    else if (timed_out) { do_flush = true; ++sdio_cfm_timeout_flushes; }
                    else if (ul_tail || dl_tail) { do_flush = true; ++sdio_cfm_tail_flushes; }
                } else {
                    do_flush = true;
                }

                if (do_flush) {
                    std::vector<uint32_t> batch = std::move(ready_cfm_hostids);
                    ready_cfm_hostids.clear();
                    ready_cfm_batches = 0U;
                    inject_sdio_rx_0x12_aggregate(batch);
                    continue;
                }
            }

            bool has_deadline = false;
            sc_core::sc_time next_due = now;
            if (!sdio_cfm_queue.empty()) {
                next_due = sdio_cfm_queue.front().due;
                has_deadline = true;
            }
            if (!ready_cfm_hostids.empty() && sc.sdio_cfm_timeout_us > 0.0 && (is_coalesced || is_piggyback || is_hybrid)) {
                const sc_core::sc_time t_due = ready_cfm_oldest_ts + timeout_dt;
                if (!has_deadline || t_due < next_due) {
                    next_due = t_due;
                    has_deadline = true;
                }
            }
            if (has_deadline) {
                if (next_due > now) {
                    wait(next_due - now, sdio_cfm_ev | sdio_credit_ev);
                } else {
                    wait(sc_core::SC_ZERO_TIME);
                }
            } else {
                wait(sdio_cfm_ev | sdio_credit_ev);
            }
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
        auto* ctrl = reinterpret_cast<volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);

        const uint32_t target_owners = uint32_t(sc.ul_aggs.size());
        const uint32_t target_dl_batches = uint32_t(sc.dl_batches.size());

        while (true) {
            bool progress = false;

            /* 1. Reap per-frame completions */
            while (ctrl->comp_cons != ctrl->comp_prod) {
                uint32_t cidx = ctrl->comp_cons & SDI1_COMP_RING_MASK;
                const uint32_t c_fid  = uint32_t(ctrl->comp_ring[cidx].frame_id);
                const uint32_t c_oid  = uint32_t(ctrl->comp_ring[cidx].owner_id);
                const uint32_t c_gen  = uint32_t(ctrl->comp_ring[cidx].generation);
                const uint32_t c_isdl = uint32_t(ctrl->comp_ring[cidx].is_dl);
                const uint32_t c_act  = uint32_t(ctrl->comp_ring[cidx].action_code);
                const uint32_t c_olen = uint32_t(ctrl->comp_ring[cidx].out_len);
                const uint32_t c_ddr  = uint32_t(ctrl->comp_ring[cidx].ddr_addr);
                const uint32_t c_dma1 = uint32_t(ctrl->comp_ring[cidx].dma1_kicks);
                const uint32_t c_req  = uint32_t(ctrl->comp_ring[cidx].tx_req_id);
                const uint32_t c_port = uint32_t(ctrl->comp_ring[cidx].egress_port);

                dma1_kicks_total += c_dma1;
                if (c_act == SDI1_ACT_CACHE_HIT || c_act == SDI1_ACT_DL_CACHE_HIT ||
                    c_act == SDI1_ACT_OVERFLOW_CACHE_HIT) {
                    ++sw_cache_hits;
                    ++sw_cache_lookups;
                } else if (c_act == SDI1_ACT_DMA_HIT || c_act == SDI1_ACT_DL_DMA_HIT ||
                           c_act == SDI1_ACT_OVERFLOW_DMA_HIT) {
                    ++sw_cache_lookups;
                }

                if (c_isdl) {
                    if (resume_profiler) {
                        resume_profiler->on_comp_posted(c_fid, c_act, sc_core::sc_time_stamp().to_seconds() * 1e9);
                    }
                    ++dl_frames_done;
                    const bool dl_fwd = (c_req != 0xFFFFFFFFU) &&
                                        (c_act == SDI1_ACT_DL_DMA_HIT ||
                                         c_act == SDI1_ACT_DL_CACHE_HIT ||
                                         c_act == SDI1_ACT_DL_STATIC_HIT);
                    if (dl_fwd) {
                        auto& info = pending_dl_tx_info[c_req];
                        info.l3_bytes += c_olen;
                        info.fwd_frames += 1U;
                        info.frame_ids.push_back(c_fid);
                    }
                } else {
                    ++ul_frames_done;
                    owner_comp_count[{c_oid, c_gen}] += 1U;
                }

                const double comp_abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
                frame_completions.push_back({
                    {"frame_id",    c_fid},
                    {"owner_id",    c_oid},
                    {"generation",  c_gen},
                    {"is_dl",       c_isdl},
                    {"action_code", c_act},
                    {"out_len",     c_olen},
                    {"ddr_addr",    c_ddr},
                    {"dma1_kicks",  c_dma1},
                    {"tx_req_id",   c_req},
                    {"egress_port", c_port},
                    {"t_comp_us",   comp_abs_us}
                });
                last_comp_us = comp_abs_us;
                ctrl->comp_cons = ctrl->comp_cons + 1U;
                progress = true;
            }

            /* 2. Reap Type-B owner releases */
            while (ctrl->owner_rel_cons != ctrl->owner_rel_prod) {
                uint32_t ridx = ctrl->owner_rel_cons & SDI1_OWNER_REL_RING_MASK;
                uint32_t oid  = ctrl->owner_rel_ring[ridx].owner_id;
                uint32_t gen  = ctrl->owner_rel_ring[ridx].generation;
                if (oid >= SDI1_AGG_OWNER_COUNT || !owner_in_use[oid] ||
                    owner_gen[oid] != gen || ctrl->owners[oid].refs != 0U) {
                    owner_err = true;
                } else {
                    owner_parse_done[oid] = true;
                }
                const uint32_t parsed_f = uint32_t(ctrl->owner_rel_ring[ridx].frames_parsed);
                owner_parsed_frames[{oid, gen}] = parsed_f;
                owner_releases.push_back({
                    {"owner_id",      oid},
                    {"generation",    gen},
                    {"frames_parsed", parsed_f},
                    {"err_offset",    uint32_t(ctrl->owner_rel_ring[ridx].err_offset)},
                    {"msg_count",     uint32_t(ctrl->owner_rel_ring[ridx].msg_count)},
                    {"pad_bytes",     uint32_t(ctrl->owner_rel_ring[ridx].pad_bytes)}
                });
                ctrl->owner_rel_cons = ctrl->owner_rel_cons + 1U;
                progress = true;
            }
            for (uint32_t oid_chk = 0U; oid_chk < SDI1_AGG_OWNER_COUNT; ++oid_chk) {
                if (owner_in_use[oid_chk] && owner_parse_done[oid_chk]) {
                    owner_in_use[oid_chk] = false;
                    owner_parse_done[oid_chk] = false;
                    ctrl->owners[oid_chk].state = SDI1_OWNER_FREE;
                    ++free_owners;
                    ++owners_released_count;
                    owner_free_ev.notify(sc_core::SC_ZERO_TIME);
                    progress = true;
                }
            }

            /* 3. Reap SDIO RX non-data msg forwards (0x12 TX confirm / 0x11 ctrl / 0x13 log) */
            while (ctrl->cfm_msg_cons != ctrl->cfm_msg_prod) {
                uint32_t midx = ctrl->cfm_msg_cons & SDI1_CFM_MSG_RING_MASK;
                const uint32_t mtype  = uint32_t(ctrl->cfm_msg_ring[midx].msg_type);
                const uint32_t mlen   = uint32_t(ctrl->cfm_msg_ring[midx].body_len);
                const uint32_t hcnt   = std::min<uint32_t>(uint32_t(ctrl->cfm_msg_ring[midx].hostid_count),
                                                           SDI1_CFM_MSG_MAX_HOSTIDS);
                const uint32_t mflags = uint32_t(ctrl->cfm_msg_ring[midx].flags);
                std::vector<uint32_t> msg_hids;
                msg_hids.reserve(hcnt);
                for (uint32_t k = 0U; k < hcnt; ++k) {
                    msg_hids.push_back(uint32_t(ctrl->cfm_msg_ring[midx].hostids[k]));
                }
                cfm_msgs_rx.push_back({
                    {"owner_id",   uint32_t(ctrl->cfm_msg_ring[midx].owner_id)},
                    {"generation", uint32_t(ctrl->cfm_msg_ring[midx].generation)},
                    {"msg_type",   mtype},
                    {"body_len",   mlen},
                    {"flags",      mflags},
                    {"hostids",    msg_hids}
                });
                if (mtype == 0x12U) {
                    ++sdio_rx_0x12_cfm_msgs;
                    if (sc.sdio_cfm_mode == "rx_0x12") {
                        if ((mflags & SDI1_CFM_MSG_FLAG_MALFORMED) != 0U || msg_hids.empty()) {
                            ++sdio_cfm_malformed_msgs;
                        } else {
                            confirm_sdio_hostids(msg_hids, true);
                        }
                    }
                } else if (mtype == 0x11U) {
                    ++sdio_rx_0x11_msgs;
                } else if (mtype == 0x13U) {
                    ++sdio_rx_0x13_msgs;
                }
                ctrl->cfm_msg_cons = ctrl->cfm_msg_cons + 1U;
                progress = true;
            }

            /* 4. Reap Stage-1 DMA2 TX aggregate completions and dispatch to egress bus */
            while (ctrl->tx_comp_cons != ctrl->tx_comp_prod) {
                uint32_t tidx   = ctrl->tx_comp_cons & SDI1_TX_COMP_RING_MASK;
                uint32_t req_id = uint32_t(ctrl->tx_comp_ring[tidx].req_id);
                uint32_t tslot  = uint32_t(ctrl->tx_comp_ring[tidx].tx_slot);
                uint32_t bid    = uint32_t(ctrl->tx_comp_ring[tidx].batch_id);
                uint32_t eport  = uint32_t(ctrl->tx_comp_ring[tidx].egress_port);
                uint32_t fcnt   = uint32_t(ctrl->tx_comp_ring[tidx].frame_count);
                uint32_t vbytes = uint32_t(ctrl->tx_comp_ring[tidx].valid_bytes);
                uint32_t bbytes = uint32_t(ctrl->tx_comp_ring[tidx].bus_bytes);
                uint32_t adescs = uint32_t(ctrl->tx_comp_ring[tidx].adma_descs);
                uint32_t pbytes = uint32_t(ctrl->tx_comp_ring[tidx].pad_bytes);
                uint32_t fhid   = uint32_t(ctrl->tx_comp_ring[tidx].first_hostid);

                if ((eport & SDI1_TX_ABORT_FLAG) != 0U) {
                    pending_dl_tx_info.erase(req_id);
                    ++tx_aborted_batches;
                    tx_aborted_frames += fcnt;
                    tx_aborts.push_back({
                        {"req_id",      req_id},
                        {"tx_slot",     tslot},
                        {"batch_id",    bid},
                        {"egress_port", eport & ~SDI1_TX_ABORT_FLAG},
                        {"frame_count", fcnt}
                    });
                    ctrl->tx_comp_cons = ctrl->tx_comp_cons + 1U;
                    progress = true;
                    continue;
                }

                if (bbytes > SDI1_AGG_SLOT_BYTES || tslot >= SDI1_AGG_OWNER_COUNT) {
                    buf_overflow_err = true;
                } else if (tx_slot_in_use_host[tslot]) {
                    tx_slot_err = true;
                } else {
                    tx_slot_in_use_host[tslot] = true;
                }
                if (bbytes > max_tx_agg_bytes) max_tx_agg_bytes = bbytes;

                ++stage1_dma2_done_batches;
                stage1_dma2_done_frames += fcnt;

                PendingDlTxInfo info;
                auto pit = pending_dl_tx_info.find(req_id);
                if (pit != pending_dl_tx_info.end()) {
                    info = std::move(pit->second);
                    pending_dl_tx_info.erase(pit);
                }
                dl_fwd_frames += info.fwd_frames;

                const double submit_abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
                const size_t tx_comp_idx = tx_completions.size();
                tx_completions.push_back({
                    {"req_id",           req_id},
                    {"tx_slot",          tslot},
                    {"batch_id",         bid},
                    {"egress_port",      eport},
                    {"frame_count",      fcnt},
                    {"valid_bytes",      vbytes},
                    {"bus_bytes",        bbytes},
                    {"adma_descs",       adescs},
                    {"pad_bytes",        pbytes},
                    {"first_hostid",     fhid},
                    {"frame_ids",        info.frame_ids},
                    {"t_submit_us",      submit_abs_us},
                    {"t_bus_start_us",   0.0},
                    {"t_egress_done_us", 0.0},
                    {"wire_hex",         ""}
                });

                if (eport == DP_PORT_SDIO_WIFI) {
                    ++stage1_sdio_dma2_batches;
                    stage1_sdio_dma2_frames += fcnt;
                    SdioTxBusJob job;
                    job.req_id       = req_id;
                    job.tx_slot      = tslot;
                    job.egress_port  = eport;
                    job.frame_count  = fcnt;
                    job.valid_bytes  = vbytes;
                    job.bus_bytes    = bbytes;
                    job.first_hostid = fhid;
                    job.tx_comp_idx  = tx_comp_idx;
                    job.l3_bytes     = info.l3_bytes;
                    job.frame_ids    = std::move(info.frame_ids);
                    sdio_tx_queue.push_back(std::move(job));
                    sdio_tx_ev.notify(sc_core::SC_ZERO_TIME);
                } else if (eport == DP_PORT_USB_RNDIS) {
                    SdioTxBusJob job;
                    job.req_id       = req_id;
                    job.tx_slot      = tslot;
                    job.egress_port  = eport;
                    job.frame_count  = fcnt;
                    job.valid_bytes  = vbytes;
                    job.bus_bytes    = bbytes;
                    job.first_hostid = 0U;
                    job.tx_comp_idx  = tx_comp_idx;
                    job.l3_bytes     = info.l3_bytes;
                    job.frame_ids    = std::move(info.frame_ids);
                    usb_tx_queue.push_back(std::move(job));
                    usb_tx_ev.notify(sc_core::SC_ZERO_TIME);
                } else {
                    /* Pure L3 baseline: completes immediately on DMA2 completion */
                    const uint32_t safe_bytes = std::min<uint32_t>(bbytes, SDI1_AGG_SLOT_BYTES);
                    const uint32_t tbase = SDI1_TX_AGG_POOL_BASE + (tslot & SDI1_AGG_OWNER_MASK) * SDI1_AGG_SLOT_BYTES;
                    const uint8_t* ptr = hyperram.raw_ptr() + (tbase - HYPERRAM_BASE);
                    const double abs_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
                    tx_completions[tx_comp_idx]["wire_hex"] = bytes_to_hex(ptr, safe_bytes);
                    tx_completions[tx_comp_idx]["t_bus_start_us"] = abs_us;
                    tx_completions[tx_comp_idx]["t_egress_done_us"] = abs_us;
                    release_tx_slot_to_fw(tslot);

                    egress_dl_pure_l3_bytes += info.l3_bytes;
                    if (abs_us > last_egress_us) last_egress_us = abs_us;
                    const double rel_us = (sc_core::sc_time_stamp() - epoch).to_seconds() * 1e6;
                    for (uint32_t fid : info.frame_ids) {
                        if (resume_profiler) resume_profiler->on_wire_done(fid, "pure_l3", abs_us * 1e3);
                        auto oit = frame_orig_arrival_us.find(fid);
                        if (oit != frame_orig_arrival_us.end()) {
                            const double lat = std::max(0.0, rel_us - oit->second);
                            dl_pure_e2e_lat_us.push_back(lat);
                            dl_e2e_lat_us.push_back(lat);
                        }
                    }
                }

                ctrl->tx_comp_cons = ctrl->tx_comp_cons + 1U;
                progress = true;
            }

            /* 4b. V0.9.6 B2: Lost-0x12 watchdog credit & hostid reclamation */
            if (sc.sdio_cfm_watchdog_us > 0.0 && !inflight_hostid_map.empty()) {
                const double now_wd_us = sc_core::sc_time_stamp().to_seconds() * 1e6;
                std::vector<uint32_t> expired;
                for (const auto& kv : inflight_hostid_map) {
                    if ((now_wd_us - kv.second.sent_us) >= sc.sdio_cfm_watchdog_us) {
                        expired.push_back(kv.first);
                    }
                }
                if (!expired.empty()) {
                    reclaim_lost_sdio_hostids(expired);
                    progress = true;
                }
            }

            const bool ul_all_done = (owners_released_count == (target_owners + injected_owners_count)) &&
                                     (dtd_hook.submitted == dtd_hook.retired);
            const bool dl_all_done = (ctrl->dl_batch_cons == target_dl_batches) &&
                                     (dl_frames_done == sc.total_expected_dl_frames);
            bool all_tx_slots_free = true;
            for (bool u : tx_slot_in_use_host) { if (u) { all_tx_slots_free = false; break; } }
            const bool bus_all_done = usb_tx_queue.empty() && !usb_bus.busy &&
                                      sdio_tx_queue.empty() && !sdio_bus.busy &&
                                      sdio_cfm_queue.empty() && ready_cfm_hostids.empty() && (sdio_inflight_frames == 0U) &&
                                      all_tx_slots_free &&
                                      (stage1_sdio_dma2_batches == stage3_tx_cfm_done_batches);
            bool all_punt_slots_free = true;
            for (uint32_t s_chk = 0U; s_chk < SDI1_PUNT_SLOT_COUNT; ++s_chk) {
                if (ctrl->punt_slot_held[s_chk] != 0U) { all_punt_slots_free = false; break; }
            }
            const bool ctrl_all_done = (ctrl_events_applied == sc.ctrl_events.size()) &&
                                       (ctrl->ctrl_inv_cons == ctrl->ctrl_inv_prod);
            if (ul_all_done && dl_all_done && bus_all_done && ctrl_all_done &&
                all_punt_slots_free &&
                pending_dl_tx_info.empty() &&
                (uint32_t(ctrl->fw_sdio_wait_depth) == 0U) &&
                (uint32_t(ctrl->fw_sdio_wait_copying) == 0U) &&
                (uint32_t(ctrl->fw_cmdq_inflight) == 0U) &&
                ctrl->comp_cons == ctrl->comp_prod &&
                ctrl->owner_rel_cons == ctrl->owner_rel_prod &&
                ctrl->tx_comp_cons == ctrl->tx_comp_prod &&
                ctrl->cfm_msg_cons == ctrl->cfm_msg_prod &&
                ctrl->punt_cons == ctrl->punt_prod) {
                sim_done = true;
                usb_tx_ev.notify(sc_core::SC_ZERO_TIME);
                sdio_tx_ev.notify(sc_core::SC_ZERO_TIME);
                sdio_cfm_ev.notify(sc_core::SC_ZERO_TIME);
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

int run_n22_elf_sdio_replay(const N22Boot& boot, const std::string& trace,
                            const std::string& scenario_path, const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram, CellularDtdTlm& dtd,
                            const sc_core::sc_signal<bool>* sig_irq1_dma1,
                            const CmdRspDma1Tlm* cmdq_dma1,
                            const sc_core::sc_signal<bool>* sig_irq2_dma2,
                            const DwAxiDmacTlm* dw_dma2) {
    (void)sig_irq2_dma2;
    SdioScenario sc = load_sdio_scenario(scenario_path, sram, hyperram);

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

    FwSdioReplayHost host("fw_sdio_replay_host", dlm, sram, hyperram, sc, timing_stats,
                          period_ns, cpu, boot.irq_mode, boot.tick_us, boot.bg_cycles, dtd_hook,
                          sig_irq1_dma1);
    local_bus.on_active_flag   = [&](uint32_t f, sc_core::sc_time ts) { host.handle_active_flag(f, ts); };
    local_bus.on_phase_hook    = [&](uint32_t v, sc_core::sc_time ts) { host.handle_phase_hook(v, ts); };
    std::unique_ptr<ResumeLatencyProfiler> resume_profiler;
    instructions.on_trap_enter = [&](sc_core::sc_time ts) {
        host.handle_trap_enter(ts);
        if (resume_profiler) resume_profiler->on_trap_enter(ts.to_seconds() * 1e9);
    };
    instructions.on_trap_exit  = [&](sc_core::sc_time ts) {
        host.handle_trap_exit(ts);
        if (resume_profiler) resume_profiler->on_trap_exit(ts.to_seconds() * 1e9);
    };
    local_bus.on_irq_ack       = [&](uint32_t mask) {
        if (mask & 1U) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    std::unique_ptr<DwCostProfiler> dw_profiler;
    if (!boot.dw_profile_out.empty()) {
        dw_profiler = std::make_unique<DwCostProfiler>(N22_ILM_BASE, N22_ILM_SIZE);
        dw_profiler->is_active_fn = [&]() { return host.boot_done && host.is_active; };
        dw_profiler->is_dma_phase_fn = [&]() {
            return host.boot_done && host.is_active && host.phase == FwSdioReplayHost::Phase::DMA;
        };
        dw_profiler->is_nat_phase_fn = [&]() {
            return host.boot_done && host.is_active && host.phase == FwSdioReplayHost::Phase::NAT;
        };
        dw_profiler->is_sched_phase_fn = [&]() {
            return host.boot_done && host.is_active && host.phase == FwSdioReplayHost::Phase::SCHED;
        };
        local_bus.profiler = dw_profiler.get();
        instructions.profiler = dw_profiler.get();
    }
    if (!boot.resume_profile_out.empty()) {
        resume_profiler = std::make_unique<ResumeLatencyProfiler>(
            boot.elf, dlm.raw_ptr(), dlm.size(), period_ns, boot.resume_profile_cap);
        resume_profiler->is_active_fn = [&]() { return host.boot_done && host.is_active; };
        resume_profiler->iss_cycles_fn = [&]() { return instructions.fetched; };
        local_bus.resume_profiler = resume_profiler.get();
        instructions.resume_profiler = resume_profiler.get();
        host.resume_profiler = resume_profiler.get();
        if (cmdq_dma1 != nullptr) {
            cmdq_dma1->set_rsp_ready_observer([&](const CmdqRspReadyEvent& ev) {
                resume_profiler->on_rsp_ready(ev);
            });
        }
    }

    sc_core::sc_start(sim_us, sc_core::SC_US);
    if (host.is_active) {
        host.set_active_internal(false, sc_core::sc_time_stamp());
    }
    PerfettoTracer::instance().dump_json(trace);

    const auto* ctrl = reinterpret_cast<const volatile n22_sdio_ctrl_t*>(dlm.raw_ptr() + SDI1_DLM_CTRL_OFFSET);
    const double cpu_busy_us = host.total_active_ns * 1e-3;
    const double unwrap_us   = host.unwrap_ns * 1e-3;
    const double nat_us      = host.nat_ns * 1e-3;
    const double encap_us    = host.encap_ns * 1e-3;
    const double dma_us      = host.dma_ns * 1e-3;
    const double sched_us    = host.sched_ns * 1e-3;
    const double isr_us      = host.isr_ns * 1e-3;

    const double epoch_us       = host.epoch.to_seconds() * 1e6;
    const double cpu_start_us   = host.have_first_activity ? host.first_activity_us : epoch_us;
    const double cpu_end_us     = std::max({host.last_egress_us, host.last_comp_us,
                                            host.last_work_active_exit_us > 0.0 ? host.last_work_active_exit_us : host.last_active_exit_us});
    const double cpu_span_us    = (cpu_end_us > cpu_start_us) ? (cpu_end_us - cpu_start_us) : 1e-6;
    const double egress_end_us  = (host.last_egress_us > epoch_us) ? host.last_egress_us : cpu_end_us;
    const double egress_span_us = (egress_end_us > epoch_us) ? (egress_end_us - epoch_us) : cpu_span_us;
    const double cfm_drain_span_us = (host.last_cfm_us > egress_end_us) ? (host.last_cfm_us - egress_end_us) : 0.0;
    const double span_us        = egress_span_us;
    const double idle_us        = (cpu_span_us > cpu_busy_us) ? (cpu_span_us - cpu_busy_us) : 0.0;
    const double util_pct       = std::min(100.0, (cpu_busy_us / cpu_span_us) * 100.0);
    const double headroom_pct   = std::max(0.0, 100.0 - util_pct);

    /* Hardware DMA1+DMA2 & Bus busy time clipped strictly to [epoch_us, egress_end_us] */
    double dma_hw_busy_us = 0.0;
    for (const auto& ev : PerfettoTracer::instance().events()) {
        if ((ev.lane == TraceLane::DMA1_NAT || ev.lane == TraceLane::DMA2_SGDMA) &&
            !ev.instant && ev.dur_us > 0.0) {
            const double a = std::max(ev.ts_us, epoch_us);
            const double b = std::min(ev.ts_us + ev.dur_us, egress_end_us);
            if (b > a) dma_hw_busy_us += (b - a);
        }
    }
    const double epoch_ns                 = epoch_us * 1e3;
    const double egress_end_ns            = egress_end_us * 1e3;
    const double dma_busy_pct             = std::min(100.0, (dma_hw_busy_us / span_us) * 100.0);
    const double hyperram_total_busy_us   = hyperram.total_busy_ns() * 1e-3;
    const double hyperram_busy_us         = hyperram.busy_ns_in_window(epoch_ns, egress_end_ns, false) * 1e-3;
    const double hyperram_busy_pct        = std::min(100.0, (hyperram_busy_us / span_us) * 100.0);
    const double hyperram_if_dma_total_busy_us = hyperram.if_dma_busy_ns() * 1e-3;
    const double hyperram_if_dma_busy_us  = hyperram.busy_ns_in_window(epoch_ns, egress_end_ns, true) * 1e-3;
    const double hyperram_if_dma_busy_pct = std::min(100.0, (hyperram_if_dma_busy_us / span_us) * 100.0);
    const double usb_window_busy_us       = host.usb_bus.busy_in_window(epoch_us, egress_end_us);
    const double sdio_window_busy_us      = host.sdio_bus.busy_in_window(epoch_us, egress_end_us);
    const double usb_window_wire_bytes    = host.usb_bus.bus_bytes_in_window(epoch_us, egress_end_us);
    const double sdio_window_bus_bytes    = host.sdio_bus.bus_bytes_in_window(epoch_us, egress_end_us);
    const double usb_busy_pct             = std::min(100.0, (usb_window_busy_us / span_us) * 100.0);
    const double sdio_busy_pct            = std::min(100.0, (sdio_window_busy_us / span_us) * 100.0);

    const uint64_t egress_dl_l3_total = host.egress_dl_usb_l3_bytes + host.egress_dl_sdio_l3_bytes + host.egress_dl_pure_l3_bytes;
    const uint64_t usb_total_wire     = host.usb_rx_wire_bytes + host.usb_tx_wire_bytes;
    const uint64_t usb_valid_l3       = host.ul_usb_l3_bytes + host.egress_dl_usb_l3_bytes;
    const uint64_t sdio_total_bus     = host.sdio_rx_bus_bytes + host.sdio_tx_bus_bytes;
    const uint64_t sdio_total_valid   = host.sdio_rx_valid_bytes + host.sdio_tx_valid_bytes;
    const uint64_t sdio_valid_l3      = host.ul_sdio_l3_bytes + host.egress_dl_sdio_l3_bytes;

    const double usb_eff_pct        = usb_total_wire ? (100.0 * double(usb_valid_l3) / double(usb_total_wire)) : 0.0;
    const double sdio_eff_pct       = sdio_total_bus ? (100.0 * double(sdio_valid_l3) / double(sdio_total_bus)) : 0.0;
    const double sdio_block_eff_pct = sdio_total_bus ? (100.0 * double(sdio_total_valid) / double(sdio_total_bus)) : 0.0;

    auto pct_of = [](std::vector<double> v, double p) -> double {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        size_t idx = size_t(std::min<double>(double(v.size() - 1), std::floor(p * double(v.size() - 1))));
        return v[idx];
    };

    const uint32_t total_frames = host.ul_frames_done + host.dl_frames_done;
    const double cyc_per_us = mhz;

    bool ul_count_ok = (host.owner_expected_frames.size() == (sc.ul_aggs.size() + host.injected_owners_count));
    for (const auto& kv : host.owner_expected_frames) {
        const auto& key = kv.first;
        const bool has_exp = kv.second.first;
        const uint32_t exp_cnt = kv.second.second;
        auto pit = host.owner_parsed_frames.find(key);
        if (pit == host.owner_parsed_frames.end()) { ul_count_ok = false; break; }
        const uint32_t parsed_cnt = pit->second;
        const uint32_t comp_cnt = host.owner_comp_count.count(key) ? host.owner_comp_count.at(key) : 0U;
        if (parsed_cnt != comp_cnt) { ul_count_ok = false; break; }
        if (has_exp && (parsed_cnt != exp_cnt || comp_cnt != exp_cnt)) { ul_count_ok = false; break; }
    }
    const bool dl_count_ok = (host.dl_frames_done == sc.total_expected_dl_frames);
    bool all_tx_slots_free_end = true;
    for (bool u : host.tx_slot_in_use_host) { if (u) { all_tx_slots_free_end = false; break; } }
    const uint32_t avail_cap_end = (sc.sdio_init_credits > sc.sdio_reserved_credits)
        ? (sc.sdio_init_credits - sc.sdio_reserved_credits) : 0U;
    bool lifecycle_ok =
        (host.stage1_sdio_dma2_batches == host.stage2_cmd53_done_batches) &&
        (host.stage2_cmd53_done_batches == host.stage3_tx_cfm_done_batches) &&
        (host.stage1_sdio_dma2_frames == host.stage2_cmd53_done_frames) &&
        (host.stage2_cmd53_done_frames == (host.stage3_tx_cfm_done_frames + host.sdio_cfm_watchdog_reclaims)) &&
        (host.sdio_inflight_frames == 0U) &&
        (host.peak_sdio_inflight_frames <= avail_cap_end) &&
        (host.sdio_free_credits == sc.sdio_init_credits) &&
        (host.sdio_credit_underflows == 0U) &&
        (host.min_sdio_free_credits >= sc.sdio_reserved_credits) &&
        (host.free_owners == SDI1_AGG_OWNER_COUNT) &&
        all_tx_slots_free_end &&
        !host.tx_slot_err &&
        !host.hostid_err &&
        !host.punt_err &&
        host.inflight_hostids.empty() &&
        host.pending_dl_tx_info.empty() &&
        ul_count_ok &&
        dl_count_ok &&
        (uint32_t(ctrl->fw_sdio_wait_depth) == 0U) &&
        (uint32_t(ctrl->fw_sdio_wait_copying) == 0U) &&
        (uint32_t(ctrl->fw_cmdq_inflight) == 0U) &&
        (uint32_t(ctrl->fw_cmdq_errs) == 0U) &&
        (host.ctrl_events_applied == sc.ctrl_events.size()) &&
        (ctrl->ctrl_inv_cons == ctrl->ctrl_inv_prod) &&
        (ctrl->punt_cons == ctrl->punt_prod) &&
        (uint32_t(ctrl->fw_ref_underflows) == 0U);
    for (uint32_t s_chk = 0U; s_chk < SDI1_PUNT_SLOT_COUNT; ++s_chk) {
        if (ctrl->punt_slot_held[s_chk] != 0U) { lifecycle_ok = false; break; }
    }

    nlohmann::json dtd_map = nlohmann::json::object();
    for (const auto& kv : host.dtd_l3_hex_by_frame) {
        dtd_map[std::to_string(kv.first)] = kv.second;
    }

    nlohmann::json out = {
        {"abi_ok",                     host.abi_ok},
        {"sim_done",                   host.sim_done},
        {"owner_err",                  host.owner_err},
        {"buf_overflow_err",           host.buf_overflow_err},
        {"tx_slot_err",                host.tx_slot_err},
        {"hostid_err",                 host.hostid_err},
        {"punt_err",                   host.punt_err},
        {"ul_count_ok",                ul_count_ok},
        {"dl_count_ok",                dl_count_ok},
        {"lifecycle_ok",               lifecycle_ok},
        {"sdio_chip_profile",          sc.sdio_chip_profile},
        {"sdio_rate_mb_s",             sc.sdio_rate_mb_s},
        {"usb_rate_mb_s",              sc.usb_rate_mb_s},
        {"n22_mhz",                    mhz},
        {"irq_mode",                   boot.irq_mode},
        {"ul_frames_done",             host.ul_frames_done},
        {"dl_frames_done",             host.dl_frames_done},
        {"ul_fwd_frames",              host.ul_fwd_frames},
        {"dl_fwd_frames",              host.dl_fwd_frames},
        {"total_frames",               total_frames},
        {"span_us",                    span_us},
        {"egress_span_us",             egress_span_us},
        {"cpu_span_us",                cpu_span_us},
        {"cfm_drain_span_us",          cfm_drain_span_us},
        {"cpu_busy_us",                cpu_busy_us},
        {"idle_us",                    idle_us},
        {"cpu_util_pct",               util_pct},
        {"cpu_headroom_pct",           headroom_pct},
        {"usb_busy_us",                usb_window_busy_us},
        {"usb_total_busy_us",          host.usb_bus.total_busy_us},
        {"usb_busy_pct",               usb_busy_pct},
        {"sdio_busy_us",               sdio_window_busy_us},
        {"sdio_total_busy_us",         host.sdio_bus.total_busy_us},
        {"sdio_busy_pct",              sdio_busy_pct},
        {"dma_hw_busy_us",             dma_hw_busy_us},
        {"dma_busy_pct",               dma_busy_pct},
        {"hyperram_busy_us",           hyperram_busy_us},
        {"hyperram_total_busy_us",     hyperram_total_busy_us},
        {"hyperram_busy_pct",          hyperram_busy_pct},
        {"hyperram_if_dma_busy_us",    hyperram_if_dma_busy_us},
        {"hyperram_if_dma_total_busy_us", hyperram_if_dma_total_busy_us},
        {"hyperram_if_dma_busy_pct",   hyperram_if_dma_busy_pct},
        {"egress_ul_mbps",             (host.ul_l3_bytes_total * 8.0) / span_us},
        {"egress_dl_usb_mbps",         (host.egress_dl_usb_l3_bytes * 8.0) / span_us},
        {"egress_dl_sdio_mbps",        (host.egress_dl_sdio_l3_bytes * 8.0) / span_us},
        {"egress_dl_pure_mbps",        (host.egress_dl_pure_l3_bytes * 8.0) / span_us},
        {"egress_dl_mbps",             (egress_dl_l3_total * 8.0) / span_us},
        {"egress_total_mbps",          ((host.ul_l3_bytes_total + egress_dl_l3_total) * 8.0) / span_us},
        {"usb_wire_mb_s",              usb_window_wire_bytes / span_us},
        {"usb_total_wire_mb_s",        double(usb_total_wire) / span_us},
        {"sdio_bus_mb_s",              sdio_window_bus_bytes / span_us},
        {"sdio_total_bus_mb_s",        double(sdio_total_bus) / span_us},
        {"dma2_mode",                  sc.dma2_mode},
        {"sdio_rx_0x12_inject",        sc.sdio_rx_0x12_inject},
        {"sdio_cfm_policy",            sc.sdio_cfm_policy},
        {"avg_sdio_tx_frames_per_batch", host.stage2_cmd53_done_batches ? (double(host.stage2_cmd53_done_frames) / double(host.stage2_cmd53_done_batches)) : 0.0},
        {"sdio_cfm_bus_pct",             std::min(100.0, (host.sdio_bus.ctrl_busy_in_window(epoch_us, egress_end_us) / span_us) * 100.0)},
        {"sdio_cfm_standalone_bus_pct",  std::min(100.0, (host.sdio_bus.standalone_ctrl_busy_in_window(epoch_us, egress_end_us) / span_us) * 100.0)},
        {"sdio_cfm_piggyback_bus_pct",   std::min(100.0, (host.sdio_bus.piggyback_ctrl_busy_in_window(epoch_us, egress_end_us) / span_us) * 100.0)},
        {"sdio_cfm_piggyback_extra_blocks",  host.sdio_bus.piggyback_extra_blocks},
        {"sdio_cfm_piggyback_extra_data_us", host.sdio_bus.piggyback_extra_data_us},
        {"sdio_cfm_piggyback_extra_gap_us",  host.sdio_bus.piggyback_extra_gap_us},
        {"sdio_cfm_piggyback_extra_us",      host.sdio_bus.piggyback_extra_us},
        {"sdio_cfm_piggyback_msgs",      host.sdio_cfm_piggyback_msgs},
        {"sdio_cfm_standalone_msgs",     host.sdio_cfm_standalone_msgs},
        {"sdio_cfm_emergency_flushes",   host.sdio_cfm_emergency_flushes},
        {"sdio_cfm_timeout_flushes",     host.sdio_cfm_timeout_flushes},
        {"sdio_cfm_coalesce_flushes",    host.sdio_cfm_coalesce_flushes},
        {"sdio_cfm_tail_flushes",        host.sdio_cfm_tail_flushes},
        {"sdio_timing_breakdown", {
            {"cmd_us",                   host.sdio_bus.cmd_total_us},
            {"gap_us",                   host.sdio_bus.gap_total_us},
            {"sched_us",                 host.sdio_bus.sched_total_us},
            {"turnaround_us",            host.sdio_bus.turnaround_total_us},
            {"turnaround_count",         host.sdio_bus.turnaround_count},
            {"data_us",                  host.sdio_bus.data_total_us},
            {"cfm_0x12_bus_us",          host.sdio_bus.cfm_0x12_bus_us},
            {"cfm_standalone_bus_us",    host.sdio_bus.cfm_standalone_bus_us},
            {"cfm_piggyback_extra_blocks", host.sdio_bus.piggyback_extra_blocks},
            {"cfm_piggyback_extra_us",   host.sdio_bus.piggyback_extra_us},
            {"injected_0x12_msgs",       host.sdio_rx_0x12_injected_msgs}
        }},
        {"usb_eff_pct",                usb_eff_pct},
        {"sdio_eff_pct",               sdio_eff_pct},
        {"sdio_block_eff_pct",         sdio_block_eff_pct},
        {"ul_e2e_p99_us",              pct_of(host.ul_e2e_lat_us, 0.99)},
        {"ul_e2e_p999_us",             pct_of(host.ul_e2e_lat_us, 0.999)},
        {"dl_e2e_p99_us",              pct_of(host.dl_e2e_lat_us, 0.99)},
        {"dl_e2e_p999_us",             pct_of(host.dl_e2e_lat_us, 0.999)},
        {"dl_usb_e2e_p99_us",          pct_of(host.dl_usb_e2e_lat_us, 0.99)},
        {"dl_sdio_e2e_p99_us",         pct_of(host.dl_sdio_e2e_lat_us, 0.99)},
        {"dl_sdio_e2e_p999_us",        pct_of(host.dl_sdio_e2e_lat_us, 0.999)},
        {"sdio_cfm_e2e_p99_us",        pct_of(host.sdio_cfm_e2e_lat_us, 0.99)},
        {"usb_queue_wait_us",          host.usb_bus.total_wait_us},
        {"sdio_queue_wait_us",         host.sdio_bus.total_wait_us},
        {"sdio_credit_wait_us",        host.sdio_credit_wait_us + host.fw_sdio_credit_wait_us},
        {"fw_sdio_credit_wait_us",     host.fw_sdio_credit_wait_us},
        {"host_sdio_credit_wait_us",   host.sdio_credit_wait_us},
        {"sdio_credit_backpressure",   std::max(host.sdio_credit_backpressure_count, uint32_t(ctrl->fw_sdio_credit_stalls))},
        {"sdio_cfm_mode",              sc.sdio_cfm_mode},
        {"sdio_timer_cfm_batches",     host.sdio_timer_cfm_batches},
        {"sdio_rx_0x12_cfm_msgs",      host.sdio_rx_0x12_cfm_msgs},
        {"sdio_rx_0x11_msgs",          host.sdio_rx_0x11_msgs},
        {"sdio_rx_0x13_msgs",          host.sdio_rx_0x13_msgs},
        {"sdio_cfm_malformed_msgs",    host.sdio_cfm_malformed_msgs},
        {"sdio_cfm_dup_hostids",       host.sdio_cfm_dup_hostids},
        {"sdio_cfm_unknown_hostids",   host.sdio_cfm_unknown_hostids},
        {"sdio_cfm_dropped_hostids",   host.sdio_cfm_dropped_hostids},
        {"sdio_cfm_watchdog_reclaims", host.sdio_cfm_watchdog_reclaims},
        {"unclosed_tx_reqs",           host.pending_dl_tx_info.size()},
        {"tx_aborted_batches",         host.tx_aborted_batches},
        {"tx_aborted_frames",          host.tx_aborted_frames},
        {"sdio_credit_underflows",     host.sdio_credit_underflows},
        {"min_sdio_free_credits",      host.min_sdio_free_credits},
        {"end_sdio_free_credits",      host.sdio_free_credits},
        {"peak_sdio_inflight_frames",  host.peak_sdio_inflight_frames},
        {"end_sdio_inflight_frames",   host.sdio_inflight_frames},
        {"stage1_dma2_done_batches",   host.stage1_dma2_done_batches},
        {"stage1_dma2_done_frames",    host.stage1_dma2_done_frames},
        {"stage1_sdio_dma2_batches",   host.stage1_sdio_dma2_batches},
        {"stage1_sdio_dma2_frames",    host.stage1_sdio_dma2_frames},
        {"stage2_cmd53_done_batches",  host.stage2_cmd53_done_batches},
        {"stage2_cmd53_done_frames",   host.stage2_cmd53_done_frames},
        {"stage3_tx_cfm_done_batches", host.stage3_tx_cfm_done_batches},
        {"stage3_tx_cfm_done_frames",  host.stage3_tx_cfm_done_frames},
        {"ul_owner_wait_us",           host.ul_owner_wait_us},
        {"dl_slot_wait_us",            host.dl_slot_wait_us},
        {"peak_ul_owners",             host.peak_ul_owners},
        {"peak_dl_slots",              host.peak_dl_slots},
        {"max_tx_agg_bytes",           host.max_tx_agg_bytes},
        {"phase_cycles_per_frame", {
            {"unwrap", total_frames ? (unwrap_us * cyc_per_us / total_frames) : 0.0},
            {"nat",    total_frames ? (nat_us * cyc_per_us / total_frames) : 0.0},
            {"encap",  total_frames ? (encap_us * cyc_per_us / total_frames) : 0.0},
            {"dma",    total_frames ? (dma_us * cyc_per_us / total_frames) : 0.0},
            {"sched",  total_frames ? (sched_us * cyc_per_us / total_frames) : 0.0},
            {"isr",    total_frames ? (isr_us * cyc_per_us / total_frames) : 0.0},
            {"total",  total_frames ? (cpu_busy_us * cyc_per_us / total_frames) : 0.0}
        }},
        {"n22_bus_stats", {
            {"ilm_fetches",  timing_stats.ilm_fetches},
            {"dlm_accesses", timing_stats.dlm_accesses},
            {"ext_accesses", timing_stats.ext_accesses},
            {"dma_polls",    timing_stats.dma_polls},
            {"dlm_delay_ns", timing_stats.dlm_delay_ns},
            {"mmio_delay_ns",timing_stats.mmio_delay_ns},
            {"dma_poll_ns",  timing_stats.dma_poll_ns}
        }},
        {"fw_counters", {
            {"fw_wfi_count",        uint32_t(ctrl->fw_wfi_count)},
            {"fw_ext_irq_count",    uint32_t(ctrl->fw_ext_irq_count)},
            {"fw_timer_irq_count",  uint32_t(ctrl->fw_timer_irq_count)},
            {"fw_isr_cycles",       uint32_t(ctrl->fw_isr_cycles)},
            {"fw_dl_preemptions",   uint32_t(ctrl->fw_dl_preemptions)},
            {"fw_ul_frames_parsed", uint32_t(ctrl->fw_ul_frames_parsed)},
            {"fw_ul_agg_errors",    uint32_t(ctrl->fw_ul_agg_errors)},
            {"fw_dl_tx_batches",    uint32_t(ctrl->fw_dl_tx_batches)},
            {"fw_usb_tx_batches",   uint32_t(ctrl->fw_usb_tx_batches)},
            {"fw_sdio_tx_batches",  uint32_t(ctrl->fw_sdio_tx_batches)},
            {"fw_sdio_tx_splits",   uint32_t(ctrl->fw_sdio_tx_splits)},
            {"fw_usb_tx_splits",    uint32_t(ctrl->fw_usb_tx_splits)},
            {"fw_sdio_rx_msgs",     uint32_t(ctrl->fw_sdio_rx_msgs)},
            {"fw_owner_releases",   uint32_t(ctrl->fw_owner_releases)},
            {"fw_ref_underflows",   uint32_t(ctrl->fw_ref_underflows)},
            {"fw_dma_err_count",      uint32_t(ctrl->fw_dma_err_count)},
            {"fw_tx_aborts",          uint32_t(ctrl->fw_tx_aborts)},
            {"fw_tx_slot_stalls",     uint32_t(ctrl->fw_tx_slot_stalls)},
            {"fw_sdio_credit_stalls", uint32_t(ctrl->fw_sdio_credit_stalls)},
            {"fw_dma2_kicks",         uint32_t(ctrl->fw_dma2_kicks)},
            {"fw_dma2_sg_chains",     uint32_t(ctrl->fw_dma2_sg_chains)},
            {"fw_dma2_sg_descs",      uint32_t(ctrl->fw_dma2_sg_descs)},
            {"fw_ctrl_inv_processed", uint32_t(ctrl->fw_ctrl_inv_processed)},
            {"fw_sw_cache_evictions", uint32_t(ctrl->fw_sw_cache_evictions)},
            {"fw_static_rule_reloads",uint32_t(ctrl->fw_static_rule_reloads)},
            {"ctrl_events_applied",   host.ctrl_events_applied},
            {"punt_ring_cap",         sc.punt_ring_cap},
            {"punt_n45_service_us",   sc.punt_n45_service_us},
            {"fw_punt_enqueued",      uint32_t(ctrl->fw_punt_enqueued)},
            {"fw_punt_ring_drops",    uint32_t(ctrl->fw_punt_ring_drops)},
            {"n45_punt_consumed",     host.n45_punt_consumed},
            {"n45_punt_peak_depth",   host.n45_punt_peak_depth},
            {"n45_punt_busy_us",      host.n45_punt_busy_us},
            {"n45_flows_installed",   host.n45_flows_installed},
            {"n45_flows_dedup",            host.n45_flows_dedup},
            {"fw_sched_high_runs",         uint32_t(ctrl->fw_sched_high_runs)},
            {"fw_sched_med_runs",          uint32_t(ctrl->fw_sched_med_runs)},
            {"fw_sched_low_runs",          uint32_t(ctrl->fw_sched_low_runs)},
            {"fw_sched_worst_slice_cyc",   uint32_t(ctrl->fw_sched_worst_slice_cyc)},
            {"fw_sched_irq_max_cyc",       uint32_t(ctrl->fw_sched_irq_max_cyc)},
            {"fw_sched_irq_nest_max",      uint32_t(ctrl->fw_sched_irq_nest_max)},
            {"fw_sched_irq_preempt_posts", uint32_t(ctrl->fw_sched_irq_preempt_posts)},
            {"fw_sched_fsm_yields",        uint32_t(ctrl->fw_sched_fsm_yields)},
            {"fw_sched_stack_used_bytes",  uint32_t(ctrl->fw_sched_stack_used_bytes)},
            {"fw_sched_stack_free_bytes",  uint32_t(ctrl->fw_sched_stack_free_bytes)},
            {"fw_cmdq_enabled",            uint32_t(ctrl->fw_cmdq_enabled)},
            {"fw_cmdq_inflight",           uint32_t(ctrl->fw_cmdq_inflight)},
            {"fw_cmdq_submitted",          uint32_t(ctrl->fw_cmdq_submitted)},
            {"fw_cmdq_reaped",             uint32_t(ctrl->fw_cmdq_reaped)},
            {"fw_cmdq_dedup_hits",         uint32_t(ctrl->fw_cmdq_dedup_hits)},
            {"fw_cmdq_bypass_hits",        uint32_t(ctrl->fw_cmdq_bypass_hits)},
            {"fw_cmdq_stale_drops",        uint32_t(ctrl->fw_cmdq_stale_drops)},
            {"fw_cmdq_peak_ctx",           uint32_t(ctrl->fw_cmdq_peak_ctx)},
            {"fw_cmdq_errs",               uint32_t(ctrl->fw_cmdq_errs)},
            {"fw_dw_enabled",              uint32_t(ctrl->fw_dw_enabled)},
            {"fw_dw_kicks",                uint32_t(ctrl->fw_dw_kicks)},
            {"fw_dw_single_xfers",         uint32_t(ctrl->fw_dw_single_xfers)},
            {"fw_dw_lli_chains",           uint32_t(ctrl->fw_dw_lli_chains)},
            {"fw_dw_lli_descs",            uint32_t(ctrl->fw_dw_lli_descs)},
            {"fw_dw_errs",                 uint32_t(ctrl->fw_dw_errs)}
        }},
        {"cmdq_hw", (cmdq_dma1 != nullptr) ? nlohmann::json{
            {"cmd_accepted",      cmdq_dma1->metrics().cmd_accepted},
            {"rsp_published",     cmdq_dma1->metrics().rsp_published},
            {"rsp_credit_stalls", cmdq_dma1->metrics().rsp_credit_stalls},
            {"inflight_stalls",   cmdq_dma1->metrics().inflight_stalls},
            {"bad_opcode_cnt",    cmdq_dma1->metrics().bad_opcode_cnt},
            {"bad_desc_cnt",      cmdq_dma1->metrics().bad_desc_cnt},
            {"axi_err_cnt",       cmdq_dma1->metrics().axi_err_cnt},
            {"aborted_cnt",       cmdq_dma1->metrics().aborted_cnt},
            {"irq_wakeup_cnt",    cmdq_dma1->metrics().irq_wakeup_cnt},
            {"peak_inflight",     cmdq_dma1->metrics().peak_inflight},
            {"peak_rsp_depth",    cmdq_dma1->metrics().peak_rsp_depth}
        } : nlohmann::json(nullptr)},
        {"cmdq_traces", (cmdq_dma1 != nullptr) ? [&]() {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& t : cmdq_dma1->metrics().traces) {
                arr.push_back({
                    {"cookie",            t.cookie},
                    {"opcode",            t.opcode},
                    {"priority",          t.priority},
                    {"status",            t.status},
                    {"t_publish_us",      t.t_publish_ns / 1000.0},
                    {"t_accept_us",       t.t_accept_ns / 1000.0},
                    {"t_engine_start_us", t.t_engine_start_ns / 1000.0},
                    {"t_engine_done_us",  t.t_engine_done_ns / 1000.0},
                    {"t_rsp_ready_us",    t.t_rsp_ready_ns / 1000.0}
                });
            }
            return arr;
        }() : nlohmann::json(nullptr)},
        {"dw_hw", (dw_dma2 != nullptr) ? [&]() {
            uint32_t xfers = 0U, llis = 0U, errs = 0U, aborts = 0U;
            uint64_t bytes = 0U;
            nlohmann::json chans = nlohmann::json::array();
            for (uint32_t c = 0U; c < DwAxiDmacTlm::NUM_CHANS; ++c) {
                const auto& cm = dw_dma2->chan_metrics()[c];
                xfers  += cm.xfers_done;
                llis   += cm.lli_fetched;
                errs   += cm.err_cnt;
                aborts += cm.abort_cnt;
                bytes  += cm.bytes_moved;
                chans.push_back({
                    {"ch", c},
                    {"xfers_done",  cm.xfers_done},
                    {"lli_fetched", cm.lli_fetched},
                    {"err_cnt",     cm.err_cnt},
                    {"abort_cnt",   cm.abort_cnt},
                    {"bytes_moved", cm.bytes_moved}
                });
            }
            return nlohmann::json{
                {"xfers_done",  xfers},
                {"lli_fetched", llis},
                {"err_cnt",     errs},
                {"abort_cnt",   aborts},
                {"bytes_moved", bytes},
                {"irq_asserts", dw_dma2->total_irq_asserts()},
                {"channels",    chans}
            };
        }() : nlohmann::json(nullptr)},
        {"dtd_l3_hex",        dtd_map},
        {"frame_completions", host.frame_completions},
        {"owner_releases",    host.owner_releases},
        {"tx_completions",    host.tx_completions},
        {"tx_aborts",         host.tx_aborts},
        {"confirmed_hostids", host.confirmed_hostids},
        {"cfm_msgs_rx",       host.cfm_msgs_rx},
        {"punt_packets",      host.punt_packets}
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << out.dump(2) << "\n";
    }
    if (dw_profiler && !boot.dw_profile_out.empty()) {
        nlohmann::json regs_j = nlohmann::json::object();
        for (const auto& kv : dw_profiler->dma2_regs) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "0x%03x", kv.first);
            regs_j[buf] = {
                {"reads", kv.second.reads},
                {"writes", kv.second.writes},
                {"read_cyc", kv.second.read_ns / period_ns},
                {"write_cyc", kv.second.write_ns / period_ns}
            };
        }
        nlohmann::json cmdq_regs_j = nlohmann::json::object();
        for (const auto& kv : dw_profiler->cmdq_regs) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "0x%03x", kv.first);
            cmdq_regs_j[buf] = {
                {"reads", kv.second.reads},
                {"writes", kv.second.writes},
                {"read_cyc", kv.second.read_ns / period_ns},
                {"write_cyc", kv.second.write_ns / period_ns}
            };
        }
        nlohmann::json pc_arr = nlohmann::json::array();
        nlohmann::json pc_ns_arr = nlohmann::json::array();
        for (uint32_t i = 0; i < dw_profiler->pc_count.size(); ++i) {
            if (dw_profiler->pc_count[i] > 0U) {
                pc_arr.push_back({
                    N22_ILM_BASE + (i << 1U),
                    dw_profiler->pc_count[i],
                    dw_profiler->pc_ns[i] / period_ns,
                    dw_profiler->pc_dma_count[i],
                    dw_profiler->pc_dma_ns[i] / period_ns
                });
                if (dw_profiler->pc_nat_ns[i] > 0.0 || dw_profiler->pc_sched_ns[i] > 0.0) {
                    pc_ns_arr.push_back({
                        N22_ILM_BASE + (i << 1U),
                        dw_profiler->pc_nat_ns[i] / period_ns,
                        dw_profiler->pc_sched_ns[i] / period_ns
                    });
                }
            }
        }
        nlohmann::json prof = {
            {"period_ns", period_ns},
            {"frames_total", total_frames},
            {"cpu_busy_cyc", host.total_active_ns / period_ns},
            {"dma_phase_cyc", host.dma_ns / period_ns},
            {"nat_phase_cyc", host.nat_ns / period_ns},
            {"sched_phase_cyc", host.sched_ns / period_ns},
            {"fence", {
                {"total_cnt", dw_profiler->fence_total_cnt},
                {"total_cyc", dw_profiler->fence_total_ns / period_ns},
                {"wo_cnt", dw_profiler->fence_wo_cnt},
                {"wo_cyc", dw_profiler->fence_wo_ns / period_ns},
                {"ir_cnt", dw_profiler->fence_ir_cnt},
                {"ir_cyc", dw_profiler->fence_ir_ns / period_ns},
                {"other_cnt", dw_profiler->fence_other_cnt},
                {"other_cyc", dw_profiler->fence_other_ns / period_ns},
                {"dma_wo_cnt", dw_profiler->dma_fence_wo_cnt},
                {"dma_wo_cyc", dw_profiler->dma_fence_wo_ns / period_ns},
                {"dma_ir_cnt", dw_profiler->dma_fence_ir_cnt},
                {"dma_ir_cyc", dw_profiler->dma_fence_ir_ns / period_ns},
                {"dma_other_cnt", dw_profiler->dma_fence_other_cnt},
                {"dma_other_cyc", dw_profiler->dma_fence_other_ns / period_ns}
            }},
            {"dlm", {
                {"reads_active", dw_profiler->dlm_reads_active},
                {"writes_active", dw_profiler->dlm_writes_active},
                {"reads_dma", dw_profiler->dlm_reads_dma},
                {"writes_dma", dw_profiler->dlm_writes_dma},
                {"read_cyc_dma", dw_profiler->dlm_read_ns_dma / period_ns},
                {"write_cyc_dma", dw_profiler->dlm_write_ns_dma / period_ns},
                {"reads_nat", dw_profiler->dlm_reads_nat},
                {"writes_nat", dw_profiler->dlm_writes_nat},
                {"reads_sched", dw_profiler->dlm_reads_sched},
                {"writes_sched", dw_profiler->dlm_writes_sched},
                {"cmd_ring_reads", dw_profiler->dlm_cmd_ring_reads},
                {"cmd_ring_writes", dw_profiler->dlm_cmd_ring_writes},
                {"rsp_ring_reads", dw_profiler->dlm_rsp_ring_reads},
                {"rsp_ring_writes", dw_profiler->dlm_rsp_ring_writes},
                {"pkt_ctx_reads", dw_profiler->dlm_pkt_ctx_reads},
                {"pkt_ctx_writes", dw_profiler->dlm_pkt_ctx_writes},
                {"eslots_reads", dw_profiler->dlm_eslots_reads},
                {"eslots_writes", dw_profiler->dlm_eslots_writes}
            }},
            {"cmdq_mmio", {
                {"reads", dw_profiler->cmdq_reads},
                {"writes", dw_profiler->cmdq_writes},
                {"read_cyc", dw_profiler->cmdq_read_ns / period_ns},
                {"write_cyc", dw_profiler->cmdq_write_ns / period_ns},
                {"by_reg", cmdq_regs_j}
            }},
            {"dma2_mmio", {
                {"reads", dw_profiler->dma2_reads},
                {"writes", dw_profiler->dma2_writes},
                {"read_cyc", dw_profiler->dma2_read_ns / period_ns},
                {"write_cyc", dw_profiler->dma2_write_ns / period_ns},
                {"reads_dma_phase", dw_profiler->dma2_reads_dma_phase},
                {"writes_dma_phase", dw_profiler->dma2_writes_dma_phase},
                {"read_cyc_dma_phase", dw_profiler->dma2_read_ns_dma_phase / period_ns},
                {"write_cyc_dma_phase", dw_profiler->dma2_write_ns_dma_phase / period_ns},
                {"by_reg", regs_j}
            }},
            {"poll_wait", {
                {"first_checks", dw_profiler->poll_first_checks},
                {"first_check_cyc", dw_profiler->poll_first_check_ns / period_ns},
                {"spin_iters", dw_profiler->poll_spin_iters},
                {"spin_mmio_cyc", dw_profiler->poll_spin_mmio_ns / period_ns},
                {"spin_loop_cyc", dw_profiler->poll_spin_loop_ns / period_ns},
                {"spin_total_cyc", dw_profiler->poll_spin_total_ns / period_ns}
            }},
            {"pc_profile", pc_arr},
            {"pc_nat_sched_profile", pc_ns_arr}
        };
        std::ofstream pfs(boot.dw_profile_out);
        pfs << prof.dump() << "\n";
    }
    if (resume_profiler && !boot.resume_profile_out.empty()) {
        if (cmdq_dma1 != nullptr) cmdq_dma1->set_rsp_ready_observer(nullptr);
        std::ofstream rfs(boot.resume_profile_out);
        rfs << resume_profiler->build_json(boot.elf, mhz).dump() << "\n";
    }

    const bool ok = host.abi_ok && host.sim_done && !host.owner_err && !host.buf_overflow_err &&
                    ul_count_ok && dl_count_ok && lifecycle_ok;
    std::cout << "[VP++ SDIO Replay] " << (ok ? "PASS" : "FAIL")
              << " chip=" << (sc.sdio_chip_profile == SDI1_CHIP_DW_ADMA ? "aic_dw_adma" : "aic_d40l_adma")
              << " frames=" << total_frames
              << std::fixed << std::setprecision(2)
              << " egress=" << out["egress_total_mbps"].get<double>() << " Mbps"
              << " cpu_headroom=" << headroom_pct << "%"
              << " sdio_busy=" << sdio_busy_pct << "%"
              << " usb_busy=" << usb_busy_pct << "%"
              << " dma_busy=" << dma_busy_pct << "%"
              << " ram_busy=" << hyperram_busy_pct << "%\n";
    return ok ? 0 : 1;
}

}  // namespace u380
