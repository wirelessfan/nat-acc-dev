/**
 * @file n22_pipe_host.hpp
 * @brief V0.9.8 Step 3 VP++ SystemC host for verifying Fixed Packet Context Pool &
 *        Non-Blocking CMD/RSP Pipeline on real RV32EMAC N22 firmware (--profile natacc_cmdq).
 */
#pragma once

#include "n22_pipe_verify_abi.h"
#include "nat_dataplane_spec_v06_3.h"
#include "models/cmd_rsp_dma1_tlm.hpp"
#include "models/dma2_sg_tlm.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <unordered_map>
#include <vector>

namespace u380 {

struct PipeIrqBridge : sc_core::sc_module {
    sc_core::sc_in<bool> irq_dma1;
    sc_core::sc_in<bool> irq_dma2;
    rv32::ISS& cpu;
    bool host_irq_level = false;
    sc_core::sc_event host_irq_ev;
    uint32_t irq_assert_cnt = 0;

    SC_HAS_PROCESS(PipeIrqBridge);

    PipeIrqBridge(sc_core::sc_module_name name, rv32::ISS& cpu_)
        : sc_core::sc_module(name),
          irq_dma1("irq_dma1"),
          irq_dma2("irq_dma2"),
          cpu(cpu_) {
        SC_METHOD(on_irq);
        sensitive << irq_dma1 << irq_dma2 << host_irq_ev;
        dont_initialize();
    }

    void set_host_irq(bool level) {
        host_irq_level = level;
        host_irq_ev.notify(sc_core::SC_ZERO_TIME);
    }

    void on_irq() {
        const bool any = irq_dma1.read() || irq_dma2.read() || host_irq_level;
        if (any) {
            irq_assert_cnt++;
            cpu.trigger_external_interrupt(MachineMode);
        } else {
            cpu.clear_external_interrupt(MachineMode);
        }
    }
};

namespace pipe_detail {

inline uint16_t rd_be16(const uint8_t* p) {
    return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

inline void wr_be16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v & 0xFFU);
}

inline void wr_be32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v & 0xFFU);
}

inline uint16_t ipv4_checksum(const uint8_t* hdr, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        if (i == 10) continue;
        sum += rd_be16(hdr + i);
    }
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return uint16_t(~sum & 0xFFFFU);
}

inline uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip, const uint8_t* tcp, size_t tcp_len) {
    uint32_t sum = 0;
    sum += (src_ip >> 16) & 0xFFFFU;
    sum += src_ip & 0xFFFFU;
    sum += (dst_ip >> 16) & 0xFFFFU;
    sum += dst_ip & 0xFFFFU;
    sum += 6U; /* IPPROTO_TCP */
    sum += uint32_t(tcp_len);
    for (size_t i = 0; i + 1 < tcp_len; i += 2) {
        if (i == 16) continue;
        sum += rd_be16(tcp + i);
    }
    if (tcp_len & 1U) sum += uint32_t(tcp[tcp_len - 1]) << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return uint16_t(~sum & 0xFFFFU);
}

inline std::vector<uint8_t> make_ipv4_tcp_pkt(uint32_t src_ip, uint32_t dst_ip,
                                              uint16_t src_port, uint16_t dst_port,
                                              uint8_t ttl, uint32_t pkt_id, size_t pkt_len) {
    std::vector<uint8_t> pkt(pkt_len, 0);
    pkt[0] = 0x45; /* IPv4, IHL=5 */
    pkt[1] = 0x00;
    wr_be16(&pkt[2], uint16_t(pkt_len));
    wr_be16(&pkt[4], uint16_t(0x1000U + pkt_id));
    wr_be16(&pkt[6], 0x4000U); /* DF */
    pkt[8] = ttl;
    pkt[9] = 6; /* TCP */
    wr_be32(&pkt[12], src_ip);
    wr_be32(&pkt[16], dst_ip);
    wr_be16(&pkt[10], ipv4_checksum(pkt.data(), 20));

    wr_be16(&pkt[20], src_port);
    wr_be16(&pkt[22], dst_port);
    wr_be32(&pkt[24], 0x10000000U + pkt_id * 64U);
    wr_be32(&pkt[28], 0x20000000U + pkt_id * 64U);
    pkt[32] = 0x50; /* Data offset = 5 (20 B) */
    pkt[33] = 0x18; /* PSH | ACK */
    wr_be16(&pkt[34], 0x4000U);
    for (size_t i = 40; i < pkt_len; ++i) {
        pkt[i] = uint8_t(((pkt_id * 31U) + i * 7U + 0x5AU) & 0xFFU);
    }
    wr_be16(&pkt[36], tcp_checksum(src_ip, dst_ip, pkt.data() + 20, pkt_len - 20));
    return pkt;
}

}  // namespace pipe_detail

struct PipeStimulusHost : sc_core::sc_module {
    struct PlannedPkt {
        uint32_t pkt_id;
        uint32_t entry_idx;
        uint32_t pkt_len;
        uint32_t flags; /* bit0=is_warmup, bit1=inject_bad_addr */
        uint32_t client_idx;
        std::vector<uint8_t> rx_bytes;
        std::vector<uint8_t> golden_egress;
        double t_rx_inject_ns = 0.0;
    };

    PipeIrqBridge* irq_bridge = nullptr;
    n22_pipe_ctrl_t* ctrl;
    uint8_t* sram_raw;
    uint8_t* ddr_raw;
    std::string scenario;
    std::vector<PlannedPkt> pkts;
    std::unordered_map<uint32_t, nat_hot_entry_t> flows;
    std::unordered_map<uint32_t, nat_client_entry_t> clients;

    SC_HAS_PROCESS(PipeStimulusHost);

    PipeStimulusHost(sc_core::sc_module_name name,
                     n22_pipe_ctrl_t* ctrl_,
                     uint8_t* sram_raw_,
                     uint8_t* ddr_raw_,
                     const std::string& scenario_)
        : sc_core::sc_module(name),
          ctrl(ctrl_),
          sram_raw(sram_raw_),
          ddr_raw(ddr_raw_),
          scenario(scenario_) {
        SC_THREAD(run_stimulus);
    }

    void seed_client(uint32_t cidx, uint32_t lan_ip, uint8_t gen) {
        nat_client_entry_t cl{};
        cl.lan_ip = lan_ip;
        cl.client_gen = gen;
        cl.flags = 1U;
        cl.dst_port = DP_PORT_USB_RNDIS;
        clients[cidx] = cl;
        std::memcpy(sram_raw + SRAM_CLIENT_OFFSET + cidx * sizeof(nat_client_entry_t),
                    &cl, sizeof(cl));
    }

    void seed_flow(uint32_t entry_idx, uint8_t cidx, uint8_t cgen, uint16_t lan_port) {
        nat_hot_entry_t e{};
        e.flags = uint8_t(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (NAT_PROTO_TCP << NAT_FLAG_PROTO_SHIFT));
        e.client_idx = cidx;
        e.client_gen = cgen;
        e.port_gen = 0U;
        e.lan_port = lan_port;
        e.remote_port = uint16_t(443U + (entry_idx & 0xFFU));
        e.remote_ip = 0xC6336400U + entry_idx;
        e.next_idx = 0xFFFFU;
        flows[entry_idx] = e;
        std::memcpy(ddr_raw + entry_idx * sizeof(nat_hot_entry_t), &e, sizeof(e));
    }

    void prepare_pkt(uint32_t pkt_id, uint32_t entry_idx, uint32_t pkt_len, uint32_t flags) {
        const auto& e = flows.at(entry_idx);
        const auto& cl = clients.at(e.client_idx);
        const uint32_t wan_ip = 0x64400001U;
        const uint16_t wan_port = uint16_t(NAT_WAN_PORT_BASE + entry_idx);
        auto rx = pipe_detail::make_ipv4_tcp_pkt(e.remote_ip, wan_ip, e.remote_port, wan_port, 64, pkt_id, pkt_len);
        auto golden = pipe_detail::make_ipv4_tcp_pkt(e.remote_ip, cl.lan_ip, e.remote_port, e.lan_port, 63, pkt_id, pkt_len);

        const uint32_t rx_off = (N22_PIPE_RX_POOL_BASE - HYPERRAM_BASE) + pkt_id * N22_PIPE_PKT_STRIDE;
        const uint32_t eg_off = (N22_PIPE_EGRESS_POOL_BASE - HYPERRAM_BASE) + pkt_id * N22_PIPE_PKT_STRIDE;
        std::memcpy(ddr_raw + rx_off, rx.data(), rx.size());
        std::memset(ddr_raw + eg_off, 0xCC, N22_PIPE_PKT_STRIDE); /* sentinel for zero ghost egress check */

        PlannedPkt pp;
        pp.pkt_id = pkt_id;
        pp.entry_idx = entry_idx;
        pp.pkt_len = pkt_len;
        pp.flags = flags;
        pp.client_idx = e.client_idx;
        pp.rx_bytes = std::move(rx);
        pp.golden_egress = std::move(golden);
        pkts.push_back(std::move(pp));
    }

    void ring_host_irq() {
        ctrl->host_irq_pending = 1U;
        if (irq_bridge) irq_bridge->set_host_irq(true);
    }

    void push_rx(size_t idx) {
        auto& p = pkts[idx];
        p.t_rx_inject_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
        uint32_t slot = ctrl->rx_prod & (N22_PIPE_MAX_PKTS - 1U);
        ctrl->rx_ring[slot].pkt_id    = p.pkt_id;
        ctrl->rx_ring[slot].entry_idx = p.entry_idx;
        ctrl->rx_ring[slot].pkt_len   = p.pkt_len;
        ctrl->rx_ring[slot].flags     = p.flags;
        ctrl->rx_prod = ctrl->rx_prod + 1U;
        ring_host_irq();
    }

    void push_ctrl_inv(uint32_t kind, uint32_t entry_idx, uint32_t client_idx, uint32_t new_gen) {
        uint32_t slot = ctrl->ctrl_inv_prod & (N22_PIPE_MAX_CTRL_INV - 1U);
        ctrl->ctrl_inv_ring[slot].kind           = kind;
        ctrl->ctrl_inv_ring[slot].entry_idx      = entry_idx;
        ctrl->ctrl_inv_ring[slot].client_idx     = client_idx;
        ctrl->ctrl_inv_ring[slot].new_client_gen = new_gen;
        ctrl->ctrl_inv_prod = ctrl->ctrl_inv_prod + 1U;
        ring_host_irq();
    }

    void wait_pkt_done(uint32_t pkt_id, double timeout_us) {
        const double deadline_ns = sc_core::sc_time_stamp().to_seconds() * 1e9 + timeout_us * 1e3;
        while (!ctrl->pkt_res[pkt_id].done &&
               sc_core::sc_time_stamp().to_seconds() * 1e9 < deadline_ns) {
            wait(200.0, sc_core::SC_NS);
        }
    }

    void run_stimulus() {
        if (irq_bridge) irq_bridge->set_host_irq(false);
        for (uint32_t c = 0; c < 4; ++c) {
            seed_client(c, 0xC0A80110U + c, 1U);
        }
        for (uint32_t f = 1; f <= 32; ++f) {
            uint8_t cidx = (f == 1 || f == 4) ? 2U : 1U;
            seed_flow(f, cidx, 1U, uint16_t(5000U + f));
        }

        if (scenario == "q1") {
            ctrl->scenario_id = N22_PIPE_SCEN_Q1_MISSHIT;
            prepare_pkt(0, 2, 128, 1U); /* warmup B */
            prepare_pkt(1, 3, 128, 1U); /* warmup C */
            prepare_pkt(2, 1, 128, 0U); /* measured A (cold miss, 20 us COPY) */
            prepare_pkt(3, 2, 128, 0U); /* measured B (warm hit) */
            prepare_pkt(4, 3, 128, 0U); /* measured C (warm hit) */
            ctrl->target_rx_count = 5U;
            ctrl->target_ctrl_inv_count = 0U;
        } else if (scenario == "q2") {
            ctrl->scenario_id = N22_PIPE_SCEN_Q2_BURST;
            /* 24 all-miss packets > 16-slot ctx pool: 4x flow 10 (dedup+order), 3x flow 11, 17 distinct */
            uint32_t pid = 0;
            for (int k = 0; k < 4; ++k) prepare_pkt(pid++, 10, 128, 0U);
            for (int k = 0; k < 3; ++k) prepare_pkt(pid++, 11, 128, 0U);
            for (uint32_t f = 12; f < 29; ++f) prepare_pkt(pid++, f, 128, 0U);
            ctrl->target_rx_count = pid;
            ctrl->target_ctrl_inv_count = 0U;
        } else if (scenario == "q6") {
            ctrl->scenario_id = N22_PIPE_SCEN_Q6_INVAL;
            prepare_pkt(0, 2, 128, 1U); /* warmup sibling flow B (client 1) */
            prepare_pkt(1, 4, 128, 1U); /* warmup flow D (client 2) */
            prepare_pkt(2, 1, 128, 0U); /* measured A (client 2, miss -> evicted mid-flight) */
            prepare_pkt(3, 2, 128, 0U); /* measured sibling B (client 1 -> must remain cache HIT!) */
            prepare_pkt(4, 1, 128, 0U); /* measured A follow-up -> must NOT hit cache (stale not filled) */
            ctrl->target_rx_count = 5U;
            ctrl->target_ctrl_inv_count = 2U;
        } else if (scenario == "q7") {
            ctrl->scenario_id = N22_PIPE_SCEN_Q7_WFI;
            for (uint32_t i = 0; i < 8; ++i) prepare_pkt(i, 1U + (i & 3U), 128, 0U);
            ctrl->target_rx_count = 8U;
            ctrl->target_ctrl_inv_count = 0U;
        } else {
            ctrl->scenario_id = N22_PIPE_SCEN_FAULT_CLOSE;
            prepare_pkt(0, 1, 128, 2U); /* inject_bad_addr -> AXI_READ_ERR */
            prepare_pkt(1, 2, 128, 0U); /* valid flow */
            prepare_pkt(2, 3, 128, 2U); /* inject_bad_addr -> AXI_READ_ERR */
            prepare_pkt(3, 4, 128, 0U); /* valid flow */
            ctrl->target_rx_count = 4U;
            ctrl->target_ctrl_inv_count = 0U;
        }

        /* Wait for firmware ready */
        while (!ctrl->fw_ready) {
            wait(100.0, sc_core::SC_NS);
        }
        wait(2.0, sc_core::SC_US);

        if (scenario == "q1") {
            /* Warmup B & C first (excluded from measured stats) */
            push_rx(0);
            push_rx(1);
            wait_pkt_done(0, 200.0);
            wait_pkt_done(1, 200.0);
            wait(5.0, sc_core::SC_US);

            /* Measured phase: A misses (20 us COPY), B & C arrive 1 us later and must egress BEFORE A's t_rsp_ready */
            push_rx(2);
            wait(1.0, sc_core::SC_US);
            push_rx(3);
            push_rx(4);
        } else if (scenario == "q2") {
            /* All-miss burst of 24 packets at once */
            for (size_t i = 0; i < pkts.size(); ++i) {
                push_rx(i);
            }
        } else if (scenario == "q6") {
            /* Warmup sibling B and D */
            push_rx(0);
            push_rx(1);
            wait_pkt_done(0, 200.0);
            wait_pkt_done(1, 200.0);
            wait(5.0, sc_core::SC_US);

            /* Inject cold miss A (20 us COPY), then mid-flight (+5 us) evict A & bump client 2 gen */
            push_rx(2);
            wait(5.0, sc_core::SC_US);
            nat_hot_entry_t dead{};
            std::memcpy(ddr_raw + 1U * sizeof(nat_hot_entry_t), &dead, sizeof(dead));
            push_ctrl_inv(N22_PIPE_INV_FLOW_EVICT, 1U, 0U, 0U);
            push_ctrl_inv(N22_PIPE_INV_CLIENT_GEN, 0U, 2U, 2U);

            /* Wait for A to finish (rejected as stale) */
            wait_pkt_done(2, 200.0);
            wait(2.0, sc_core::SC_US);

            /* Inject unaffected sibling B (must still be cache HIT) and follow-up A (must NOT hit cache) */
            push_rx(3);
            push_rx(4);
        } else if (scenario == "q7") {
            /* Let N22 enter WFI first (tick=0), then wake with first batch */
            wait(5.0, sc_core::SC_US);
            for (size_t i = 0; i < 4; ++i) push_rx(i);
            for (uint32_t i = 0; i < 4; ++i) wait_pkt_done(i, 300.0);

            /* Let N22 return to idle WFI, then wake with delayed tail batch */
            wait(80.0, sc_core::SC_US);
            for (size_t i = 4; i < 8; ++i) push_rx(i);
        } else {
            for (size_t i = 0; i < pkts.size(); ++i) push_rx(i);
        }
    }
};

int run_n22_elf_pipe_verify(const N22Boot& boot, const std::string& trace,
                            const std::string& scenario, const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram,
                            sc_core::sc_signal<bool>& sig_irq1_dma1,
                            sc_core::sc_signal<bool>& sig_irq2_dma2,
                            const CmdRspDma1Tlm* cmdq_dma1,
                            const Dma2SgTlm* dma2_sg) {
    const double period_ns = 1000.0 / mhz;
    const sc_core::sc_time period(period_ns, sc_core::SC_NS);
    tlm::tlm_global_quantum::instance().set(period * 10);
    VPPP_PROPERTY_SET("ISS", "clock_cycle_period", sc_core::sc_time, period);
    VPPP_PROPERTY_SET("ISS", "use_legacy_instr_clock_cycle_model", uint64_t, 0);

    SimpleMemTlm ilm("n22_ilm", N22_ILM_SIZE, 0, 1600);
    LocalMemory code(ilm, N22_ILM_BASE);
    LocalMemory data(dlm, N22_DLM_BASE);
    std::memset(dlm.raw_ptr(), 0, dlm.size());
    std::memset(sram.raw_ptr(), 0, sram.size());
    const uint32_t entry = load_image(boot.elf, code, data);

    auto* ctrl = reinterpret_cast<n22_pipe_ctrl_t*>(sram.raw_ptr() + (N22_PIPE_CTRL_ADDR - ONCHIP_SRAM_BASE));
    ctrl->magic = N22_PIPE_CTRL_MAGIC;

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
    cpu.block_on_wfi(true);
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);

    PipeIrqBridge irq_bridge("pipe_irq_bridge", cpu);
    irq_bridge.irq_dma1(sig_irq1_dma1);
    irq_bridge.irq_dma2(sig_irq2_dma2);

    PipeStimulusHost stim("pipe_stim_host", ctrl, sram.raw_ptr(), hyperram.raw_ptr(), scenario);
    stim.irq_bridge = &irq_bridge;

    local_bus.on_irq_ack = [&](uint32_t mask) {
        if (mask & 1U) {
            irq_bridge.set_host_irq(false);
            if (!sig_irq1_dma1.read() && !sig_irq2_dma2.read()) {
                cpu.clear_external_interrupt(MachineMode);
            }
        }
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    sc_core::sc_start(sim_us, sc_core::SC_US);
    PerfettoTracer::instance().dump_json(trace);

    const bool finished = (ctrl->done_magic == N22_PIPE_DONE_MAGIC);

    /* Index DMA1 hardware traces by cookie */
    std::unordered_map<uint32_t, CmdqTraceEntry> trace_by_cookie;
    if (cmdq_dma1) {
        for (const auto& t : cmdq_dma1->metrics().traces) {
            trace_by_cookie[t.cookie] = t;
        }
    }
    const auto& dma2_times = dma2_sg ? dma2_sg->job_done_ns() : std::vector<double>{};

    bool all_bytes_ok = true;
    bool zero_ghost_egress = true;
    nlohmann::json pkt_arr = nlohmann::json::array();

    for (const auto& pp : stim.pkts) {
        const auto& res = ctrl->pkt_res[pp.pkt_id];
        const uint32_t eg_off = (N22_PIPE_EGRESS_POOL_BASE - HYPERRAM_BASE) + pp.pkt_id * N22_PIPE_PKT_STRIDE;
        const uint8_t* eg_ptr = hyperram.raw_ptr() + eg_off;

        bool bytes_ok = false;
        bool untouched = true;
        for (size_t i = 0; i < pp.pkt_len; ++i) {
            if (eg_ptr[i] != 0xCC) { untouched = false; break; }
        }

        if (res.action == N22_PIPE_ACT_FWD_HIT || res.action == N22_PIPE_ACT_FWD_MISS) {
            bytes_ok = (std::memcmp(eg_ptr, pp.golden_egress.data(), pp.pkt_len) == 0);
            if (!bytes_ok) all_bytes_ok = false;
        } else {
            bytes_ok = untouched;
            if (!untouched) zero_ghost_egress = false;
        }

        double t_publish_ns = -1.0;
        double t_rsp_ready_ns = -1.0;
        if (res.cookie != 0U) {
            auto it = trace_by_cookie.find(res.cookie);
            if (it != trace_by_cookie.end()) {
                t_publish_ns = it->second.t_publish_ns;
                t_rsp_ready_ns = it->second.t_rsp_ready_ns;
            }
        }
        double t_egress_ns = -1.0;
        if (res.dma2_job_seq > 0U && res.dma2_job_seq <= dma2_times.size()) {
            t_egress_ns = dma2_times[res.dma2_job_seq - 1U];
        }

        pkt_arr.push_back({
            {"pkt_id", pp.pkt_id},
            {"entry_idx", pp.entry_idx},
            {"is_warmup", (pp.flags & 1U) != 0U},
            {"inject_bad_addr", (pp.flags & 2U) != 0U},
            {"done", res.done != 0U},
            {"action", res.action},
            {"cookie", res.cookie},
            {"dma2_job_seq", res.dma2_job_seq},
            {"t_rx_inject_ns", pp.t_rx_inject_ns},
            {"t_publish_ns", t_publish_ns},
            {"t_rsp_ready_ns", t_rsp_ready_ns},
            {"t_egress_ns", t_egress_ns},
            {"bytes_ok", bytes_ok},
            {"egress_untouched", untouched},
        });
    }

    nlohmann::json report = {
        {"scenario", scenario},
        {"finished", finished},
        {"all_bytes_ok", all_bytes_ok},
        {"zero_ghost_egress", zero_ghost_egress},
        {"dma1_busy_wait_cycles", ctrl->dma1_busy_wait_cycles},
        {"dma1_cmds_issued", ctrl->dma1_cmds_issued},
        {"dma1_rsps_reaped", ctrl->dma1_rsps_reaped},
        {"dma1_dedup_hits", ctrl->dma1_dedup_hits},
        {"cache_hits", ctrl->cache_hits},
        {"cache_misses", ctrl->cache_misses},
        {"cache_fills", ctrl->cache_fills},
        {"stale_rsp_rejected", ctrl->stale_rsp_rejected},
        {"fault_punts", ctrl->fault_punts},
        {"free_ctx_end", ctrl->free_ctx_end},
        {"free_entry_slots_end", ctrl->free_entry_slots_end},
        {"inflight_end", ctrl->inflight_end},
        {"src_slots_unreclaimed", ctrl->src_slots_unreclaimed},
        {"peak_active_ctx", ctrl->peak_active_ctx},
        {"backpressure_stalls", ctrl->backpressure_stalls},
        {"wfi_count", ctrl->wfi_count},
        {"irq_count", ctrl->irq_count},
        {"irq_arm_count", ctrl->irq_arm_count},
        {"fsm_yields", ctrl->fsm_yields},
        {"stack_used_bytes", ctrl->stack_used_bytes},
        {"stack_free_bytes", ctrl->stack_free_bytes},
        {"high_rsp_runs", ctrl->high_rsp_runs},
        {"high_data_runs", ctrl->high_data_runs},
        {"med_ctrl_runs", ctrl->med_ctrl_runs},
        {"low_diag_runs", ctrl->low_diag_runs},
        {"vp_irq_assert_cnt", irq_bridge.irq_assert_cnt},
        {"elapsed_us", sc_core::sc_time_stamp().to_seconds() * 1e6},
        {"packets", pkt_arr},
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << report.dump(2) << "\n";
    }

    std::cout << "[VP++ PIPE Verify] scen=" << scenario
              << " finished=" << finished
              << " bytes_ok=" << all_bytes_ok
              << " zero_ghost=" << zero_ghost_egress
              << " busy_wait=" << ctrl->dma1_busy_wait_cycles
              << " cmds=" << ctrl->dma1_cmds_issued
              << " dedup=" << ctrl->dma1_dedup_hits
              << " hits=" << ctrl->cache_hits
              << " misses=" << ctrl->cache_misses
              << " stale_rej=" << ctrl->stale_rsp_rejected
              << " fault_punt=" << ctrl->fault_punts
              << " free_ctx=" << ctrl->free_ctx_end
              << " free_eslot=" << ctrl->free_entry_slots_end
              << " wfi=" << ctrl->wfi_count
              << " elapsed_us=" << (sc_core::sc_time_stamp().to_seconds() * 1e6) << "\n";
    return (finished && all_bytes_ok && zero_ghost_egress) ? 0 : 1;
}

}  // namespace u380
