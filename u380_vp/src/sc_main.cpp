/**
 * @file sc_main.cpp
 * @brief U380 5G NR RedCap MiFi — Top-Level SystemC / TLM-2.0 Virtual Platform Assembly.
 */

#include <systemc>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

#include "u380_mem_map.hpp"
#include "perfetto_tracer.hpp"
#include "axi_xbar_tlm.hpp"
#include "hyperram_tlm.hpp"
#include "nat_dma1_tlm.hpp"
#include "cmd_rsp_dma1_tlm.hpp"
#include "dma2_sg_tlm.hpp"
#include "dw_axi_dmac_tlm.hpp"
#include "usb_rndis_tlm.hpp"
#include "sdio_wifi_tlm.hpp"
#include "cellular_dtd_tlm.hpp"
#include "n22_vp.hpp"
#include "core0_n45_stub.hpp"
#include "core2_n22_stub.hpp"

int sc_main(int argc, char* argv[]) {
    using namespace u380;

    double      sim_us         = 3000.0;
    HyperRamTiming ram;
    ReplayTiming timing;
    bool explicit_bw = false;
    bool explicit_ns = false;
    double      n45_mhz        = 614.0;
    double      n22_mhz        = 200.0;
    double      usb_rate_mbps  = 110.0;   /* 5G NR RedCap UL 110 Mbps (set 220 for DL) */
    uint32_t    dma1_outstand  = NAT_CH1_AXI_OUTSTANDING;
    std::string trace_out      = "u380_trace.json";
    std::string replay_path;
    std::string bidi_replay_path;
    std::string rndis_replay_path;
    std::string rndis_out_path;
    std::string sdio_replay_path;
    std::string sdio_out_path;
    std::string sched_verify_out_path;
    std::string cmdq_verify_out_path;
    std::string pipe_verify_out_path;
    std::string dw_verify_out_path;
    std::string pipe_scenario = "q1";
    uint32_t    cmdq_max_inflight  = U380_CMDQ_DEFAULT_MAX_INFLIGHT;
    double      cmdq_copy_delay_us = 0.0;
    uint32_t    cmdq_seed_idx      = 0U;
    std::string program_path;
    N22Boot boot;
    std::string results_path   = "packets.tsv";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--sim-us" && i + 1 < argc)        sim_us        = std::stod(argv[++i]);
        else if (arg == "--latency-cyc" && i + 1 < argc) {
            // Legacy latency is expressed in 5 ns ticks for both directions.
            ram.legacy_setup_ns = std::stod(argv[++i]) * 5.0;
        }
        else if (arg == "--read-ns" && i + 1 < argc) {
            ram.read32_ns = std::stod(argv[++i]);
            explicit_ns = true;
        }
        else if (arg == "--write-ns" && i + 1 < argc) {
            ram.write32_ns = std::stod(argv[++i]);
            explicit_ns = true;
        }
        else if (arg == "--n45-mhz" && i + 1 < argc) n45_mhz = std::stod(argv[++i]);
        else if (arg == "--n22-mhz" && i + 1 < argc) n22_mhz = std::stod(argv[++i]);
        else if (arg == "--dma2-bw-mbps" && i + 1 < argc) {
            ram.stream_mb_s = std::stod(argv[++i]);
            explicit_bw = true;
        }
        else if (arg == "--usb-mbps" && i + 1 < argc) usb_rate_mbps = std::stod(argv[++i]);
        else if (arg == "--dma1-out" && i + 1 < argc) dma1_outstand = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--trace-out" && i + 1 < argc) trace_out    = argv[++i];
        else if (arg == "--replay" && i + 1 < argc) replay_path = argv[++i];
        else if (arg == "--bidi-replay" && i + 1 < argc) bidi_replay_path = argv[++i];
        else if (arg == "--rndis-replay" && i + 1 < argc) rndis_replay_path = argv[++i];
        else if (arg == "--rndis-out" && i + 1 < argc) rndis_out_path = argv[++i];
        else if (arg == "--sdio-replay" && i + 1 < argc) sdio_replay_path = argv[++i];
        else if (arg == "--sdio-out" && i + 1 < argc) sdio_out_path = argv[++i];
        else if (arg == "--sched-verify-out" && i + 1 < argc) sched_verify_out_path = argv[++i];
        else if (arg == "--cmdq-verify-out" && i + 1 < argc) cmdq_verify_out_path = argv[++i];
        else if (arg == "--pipe-verify-out" && i + 1 < argc) pipe_verify_out_path = argv[++i];
        else if (arg == "--dw-verify-out" && i + 1 < argc) dw_verify_out_path = argv[++i];
        else if (arg == "--pipe-scenario" && i + 1 < argc) pipe_scenario = argv[++i];
        else if (arg == "--cmdq-max-inflight" && i + 1 < argc) cmdq_max_inflight = static_cast<uint32_t>(std::stoul(argv[++i], nullptr, 0));
        else if (arg == "--cmdq-copy-delay-us" && i + 1 < argc) cmdq_copy_delay_us = std::stod(argv[++i]);
        else if (arg == "--cmdq-seed-idx" && i + 1 < argc) cmdq_seed_idx = static_cast<uint32_t>(std::stoul(argv[++i], nullptr, 0));
#ifdef U380_VPPP
        else if (arg == "--elf" && i + 1 < argc) boot.elf = argv[++i];
        else if (arg == "--trace-insns") boot.trace_insns = true;
        else if (arg == "--dw-profile" && i + 1 < argc) boot.dw_profile_out = argv[++i];
        else if (arg == "--resume-profile" && i + 1 < argc) boot.resume_profile_out = argv[++i];
        else if (arg == "--resume-profile-cap" && i + 1 < argc) boot.resume_profile_cap = static_cast<uint32_t>(std::stoul(argv[++i], nullptr, 0));
        else if (arg == "--inject-dma2-err" && i + 1 < argc) boot.inject_dma2_err = std::stoi(argv[++i]);
        else if (arg == "--irq-mode" && i + 1 < argc) boot.irq_mode = argv[++i];
        else if (arg == "--tick-us" && i + 1 < argc) boot.tick_us = std::stod(argv[++i]);
        else if (arg == "--bg-cycles" && i + 1 < argc) boot.bg_cycles = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--until-uart" && i + 1 < argc) boot.until_uart = argv[++i];
        else if (arg == "--profile" && i + 1 < argc) {
            std::string profile = argv[++i];
            if (profile == "natacc_target") {
                boot.target = true;
                boot.cmdq_profile = false;
            } else if (profile == "natacc_cmdq") {
                boot.target = true;
                boot.cmdq_profile = true;
                boot.dw_dma2_profile = false;
            } else if (profile == "natacc_cmdq_dw") {
                boot.target = true;
                boot.cmdq_profile = true;
                boot.dw_dma2_profile = true;
            } else if (profile == "u380_silicon") {
                boot.target = false;
                boot.cmdq_profile = false;
            } else {
                return 2;
            }
        }
#endif
        else if (arg == "--schedule" && i + 1 < argc) timing.schedule = argv[++i];
        else if (arg == "--dma-program" && i + 1 < argc) program_path = argv[++i];
        else if (arg == "--dtd-depth" && i + 1 < argc) timing.depth = std::stoul(argv[++i]);
        else if (arg == "--dtd-us" && i + 1 < argc) timing.dtd_us = std::stod(argv[++i]);
        else if (arg == "--wake-cycles" && i + 1 < argc) timing.wake_cycles = std::stoul(argv[++i]);
        else if (arg == "--s2-cycles" && i + 1 < argc) timing.s2_cycles = std::stoul(argv[++i]);
        else if (arg == "--results-out" && i + 1 < argc) results_path = argv[++i];
        else {
            std::cerr << "Unknown or incomplete option: " << arg << "\n";
            return 2;
        }
    }

    if ((boot.irq_mode != "poll" && boot.irq_mode != "wfi" && boot.irq_mode != "irq") ||
        !std::isfinite(boot.tick_us) || boot.tick_us < 0.0) {
        std::cerr << "Invalid --irq-mode (expected poll|wfi|irq) or --tick-us\n";
        return 2;
    }
    if ((!boot.elf.empty() && (((!replay_path.empty() || !bidi_replay_path.empty()) && !boot.target) || !(sim_us > 0 && std::isfinite(sim_us)))) ||
        (boot.elf.empty() && (boot.trace_insns || boot.target || !boot.until_uart.empty())) ||
        (boot.target && !boot.until_uart.empty())) {
        std::cerr << "Use standalone --elf with a positive simulation window. UART requires u380_silicon.\n";
        return 2;
    }
    constexpr auto pool_bytes = HYPERRAM_SIZE - (DDR_PKT_POOL_BASE - HYPERRAM_BASE);
    if (!timing.depth || timing.depth > pool_bytes / UlReplay::slot_bytes ||
        !std::isfinite(timing.dtd_us) || timing.dtd_us < 0 ||
        (timing.schedule != "serial" && timing.schedule != "event" &&
         timing.schedule != "spin" && timing.schedule != "hybrid" && timing.schedule != "rv32") ||
        (timing.schedule == "rv32") != !program_path.empty() ||
        (!program_path.empty() && replay_path.empty())) {
        std::cerr << "Invalid replay timing or schedule\n";
        return 2;
    }
    if (ram.legacy_setup_ns && !explicit_bw) ram.stream_mb_s = 200.0;
    constexpr double wire32_ns = 32 * HyperRamTiming::wire_ns_per_byte;
    if ((ram.legacy_setup_ns && (explicit_ns || !std::isfinite(*ram.legacy_setup_ns) || *ram.legacy_setup_ns < 0)) ||
        !std::isfinite(ram.read32_ns) || ram.read32_ns < wire32_ns ||
        !std::isfinite(ram.write32_ns) || ram.write32_ns < wire32_ns ||
        !std::isfinite(ram.stream_mb_s) || ram.stream_mb_s <= 0 ||
        (!ram.legacy_setup_ns && ram.stream_mb_s > 1536) ||
        !(n45_mhz > 0 && n45_mhz <= 1e6) || !(n22_mhz > 0 && n22_mhz <= 1e6)) {
        std::cerr << "Invalid HyperRAM timing or core frequency\n";
        return 2;
    }

    /* 1. Instantiate Interconnect & Memories */
    AxiXbarTlm   xbar("axi_xbar");
    const bool board = !boot.elf.empty() && !boot.target;
    const auto dlm_base = board ? BOARD_DLM_BASE : N22_DLM_BASE;
    const auto dlm_size = board ? BOARD_DLM_SIZE : N22_DLM_SIZE;
    SimpleMemTlm n22_dlm("n22_dlm", dlm_size, 1000.0 / n22_mhz, 1600.0);
    SimpleMemTlm onchip_sram("onchip_sram", ONCHIP_SRAM_SIZE, 20.0, 1200.0);
    HyperRamTlm hyperram("hyperram", HYPERRAM_SIZE, ram);

    /* 2. Instantiate Peripherals */
    std::unique_ptr<NatDma1Tlm>    dma1_legacy;
    std::unique_ptr<CmdRspDma1Tlm> dma1_cmdq;
    if (boot.cmdq_profile) {
        dma1_cmdq = std::make_unique<CmdRspDma1Tlm>(
            "nat_dma1_cmdq", cmdq_max_inflight, n22_mhz,
            cmdq_copy_delay_us * 1000.0, cmdq_seed_idx);
    } else {
        dma1_legacy = std::make_unique<NatDma1Tlm>("nat_dma1", dma1_outstand);
    }
    std::unique_ptr<Dma2SgTlm>    dma2_legacy;
    std::unique_ptr<DwAxiDmacTlm> dma2_dw;
    const uint32_t dma2_chunk = static_cast<uint32_t>(ram.legacy_setup_ns ? 256 : HyperRamTiming::window_bytes);
    if (boot.dw_dma2_profile) {
        dma2_dw = std::make_unique<DwAxiDmacTlm>("dma2_dw_axi", dma2_chunk, true);
    } else {
        dma2_legacy = std::make_unique<Dma2SgTlm>("dma2_sgdma", dma2_chunk);
    }
    UsbRndisTlm    usb("usb_rndis", usb_rate_mbps, 16384U);
    SdioWifiTlm    sdio("sdio_wifi");
    CellularDtdTlm dtd("cell_dtd");

    /* 3. Bind DMA and peripheral initiators -> AXI Crossbar */
    if (dma1_cmdq) dma1_cmdq->axi_sock.bind(xbar.in_sock);
    else           dma1_legacy->axi_sock.bind(xbar.in_sock);
    if (dma2_dw) dma2_dw->axi_sock.bind(xbar.in_sock);
    else         dma2_legacy->axi_sock.bind(xbar.in_sock);
    usb.axi_sock.bind(xbar.in_sock);
    sdio.axi_sock.bind(xbar.in_sock);
    dtd.axi_sock.bind(xbar.in_sock);

    /* 4. Bind AXI Crossbar -> Targets & Register Address Routes */
    xbar.out_sock.bind(n22_dlm.target_sock);     xbar.add_route(dlm_base, dlm_size, 0);
    xbar.out_sock.bind(onchip_sram.target_sock); xbar.add_route(ONCHIP_SRAM_BASE, ONCHIP_SRAM_SIZE, 1);
    xbar.out_sock.bind(hyperram.target_sock);    xbar.add_route(HYPERRAM_BASE, HYPERRAM_SIZE, 2);
    if (dma1_cmdq) xbar.out_sock.bind(dma1_cmdq->cfg_sock);
    else           xbar.out_sock.bind(dma1_legacy->cfg_sock);
    xbar.add_route(DMA1_NAT_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 3);
    if (dma2_dw) xbar.out_sock.bind(dma2_dw->cfg_sock);
    else         xbar.out_sock.bind(dma2_legacy->cfg_sock);
    xbar.add_route(DMA2_SG_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 4);
    xbar.out_sock.bind(sdio.cfg_sock);           xbar.add_route(SDIO_WIFI_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 5);
    xbar.out_sock.bind(dtd.cfg_sock);            xbar.add_route(CELL_DTD_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 6);

    /* 5. Bind IRQ Signals */
    sc_core::sc_signal<bool>     sig_irq_usb("sig_irq_usb");
    sc_core::sc_signal<uint32_t> sig_usb_bank("sig_usb_bank");
    sc_core::sc_signal<bool>     sig_irq1_dma1("sig_irq1_dma1");
    sc_core::sc_signal<bool>     sig_irq2_dma2("sig_irq2_dma2");
    sc_core::sc_signal<bool>     sig_irq_sdio("sig_irq_sdio");
    sc_core::sc_signal<bool>     sig_irq_dtd("sig_irq_dtd");

    usb.irq_rx(sig_irq_usb);
    usb.rx_bank_out(sig_usb_bank);
    if (dma1_cmdq) dma1_cmdq->irq_done(sig_irq1_dma1);
    else           dma1_legacy->irq_done(sig_irq1_dma1);
    if (dma2_dw) dma2_dw->irq_done(sig_irq2_dma2);
    else         dma2_legacy->irq_done(sig_irq2_dma2);
    sdio.irq_rx(sig_irq_sdio);
    dtd.irq_dl_rx(sig_irq_dtd);

#ifdef U380_VPPP
    if (!boot.elf.empty()) {
        usb.enabled = false;
        try {
            if (!cmdq_verify_out_path.empty()) {
                return run_n22_elf_cmdq_verify(boot, trace_out, cmdq_verify_out_path,
                                               n22_mhz, sim_us, xbar, n22_dlm, onchip_sram,
                                               sig_irq1_dma1, dma1_cmdq.get());
            }
            if (!dw_verify_out_path.empty()) {
                return run_n22_elf_dw_verify(boot, trace_out, dw_verify_out_path,
                                             n22_mhz, sim_us, xbar, n22_dlm, onchip_sram, hyperram,
                                             sig_irq2_dma2, dma2_dw.get());
            }
            if (!pipe_verify_out_path.empty()) {
                return run_n22_elf_pipe_verify(boot, trace_out, pipe_scenario, pipe_verify_out_path,
                                               n22_mhz, sim_us, xbar, n22_dlm, onchip_sram, hyperram,
                                               sig_irq1_dma1, sig_irq2_dma2, dma1_cmdq.get(), dma2_legacy.get());
            }
            if (!sched_verify_out_path.empty()) {
                return run_n22_elf_sched_verify(boot, trace_out, sched_verify_out_path,
                                                n22_mhz, sim_us, xbar, n22_dlm, onchip_sram);
            }
            if (!sdio_replay_path.empty()) {
                return run_n22_elf_sdio_replay(boot, trace_out, sdio_replay_path, sdio_out_path,
                                               n22_mhz, sim_us, xbar, n22_dlm, onchip_sram, hyperram, dtd,
                                               dma1_cmdq ? &sig_irq1_dma1 : nullptr, dma1_cmdq.get(),
                                               dma2_dw ? &sig_irq2_dma2 : nullptr, dma2_dw.get());
            }
            if (!rndis_replay_path.empty()) {
                return run_n22_elf_rndis_replay(boot, trace_out, rndis_replay_path, rndis_out_path,
                                                n22_mhz, sim_us, xbar, n22_dlm, onchip_sram, hyperram, dtd);
            }
            if (!bidi_replay_path.empty()) {
                std::ifstream input(bidi_replay_path);
                if (!input) { std::cerr << "Cannot open " << bidi_replay_path << "\n"; return 2; }
                std::ofstream fw_results(results_path);
                if (!fw_results) return 1;
                BidiReplay fw_bidi(input, fw_results);
                fw_bidi.timing = timing;
                if (fw_bidi.ul_pool_bytes() + fw_bidi.dl_pool_bytes() > pool_bytes) {
                    std::cerr << "Bidi UL+DL packet pool exceeds HyperRAM bounds\n";
                    return 2;
                }
                Core0N45Stub core0_fw("core0_n45", n45_mhz);
                core0_fw.axi_sock.bind(xbar.in_sock);
                core0_fw.bidi = dtd.bidi = &fw_bidi;
                int rc = run_n22_elf_bidi_replay(boot, trace_out, n22_mhz, sim_us,
                                                 xbar, n22_dlm, onchip_sram, hyperram,
                                                 fw_bidi, core0_fw.bidi_ready_);
                fw_results.close();
                return rc;
            }
            if (!replay_path.empty()) {
                std::ifstream input(replay_path);
                if (!input) { std::cerr << "Cannot open " << replay_path << "\n"; return 2; }
                std::ofstream fw_results(results_path);
                if (!fw_results) return 1;
                UlReplay fw_replay(input, fw_results);
                fw_replay.timing = timing;
                Core0N45Stub core0_fw("core0_n45", n45_mhz);
                core0_fw.axi_sock.bind(xbar.in_sock);
                core0_fw.replay = dtd.replay = &fw_replay;
                int rc = run_n22_elf_replay(boot, trace_out, n22_mhz, sim_us,
                                            xbar, n22_dlm, onchip_sram, fw_replay);
                fw_results.close();
                return rc;
            }
            return run_n22_elf(boot, trace_out, n22_mhz, sim_us, xbar, n22_dlm, onchip_sram);
        } catch (const std::exception& error) {
            std::cerr << "N22 ELF failed: " << error.what() << "\n";
            return 1;
        }
    }
#endif

    /* 6. Behavioral cores for USB and packet replay */
    Core0N45Stub core0("core0_n45", n45_mhz);
    Core2N22Stub core2("core2_n22", n22_mhz);
    if (!program_path.empty()) {
        std::ifstream program(program_path, std::ios::binary);
        unsigned char word[4];
        while (program.read(reinterpret_cast<char*>(word), sizeof(word))) {
            core2.dma_program.push_back(word[0] | (word[1] << 8) | (word[2] << 16) |
                                        (uint32_t(word[3]) << 24));
            if (core2.dma_program.size() > N22_ILM_SIZE / 4) break;
        }
        if (!program.eof() || program.gcount() || core2.dma_program.empty()) {
            std::cerr << "Expected a word-aligned uncompressed RV32E DMA image within N22 ILM\n";
            return 2;
        }
    }
    std::ofstream results;
    std::unique_ptr<UlReplay> replay;
    std::unique_ptr<BidiReplay> bidi;
    if (!bidi_replay_path.empty()) {
        std::ifstream input(bidi_replay_path);
        if (!input) { std::cerr << "Cannot open " << bidi_replay_path << "\n"; return 2; }
        try {
            bidi = std::make_unique<BidiReplay>(input, results);
            bidi->timing = timing;
            if (bidi->ul_pool_bytes() + bidi->dl_pool_bytes() > pool_bytes) {
                std::cerr << "Bidi UL+DL packet pool exceeds HyperRAM bounds\n";
                return 2;
            }
        } catch (const std::exception& error) {
            std::cerr << "Invalid bidi replay: " << error.what() << "\n";
            return 2;
        }
        results.open(results_path);
        if (!results) return 1;
        usb.enabled = false;
        core0.bidi = core2.bidi = dtd.bidi = bidi.get();
        core2.bidi_ready = &core0.bidi_ready_;
    } else if (!replay_path.empty()) {
        std::ifstream input(replay_path);
        if (!input) {
            std::cerr << "Cannot open " << replay_path << "\n";
            return 2;
        }
        try {
            replay = std::make_unique<UlReplay>(input, results);
            replay->timing = timing;
        } catch (const std::exception& error) {
            std::cerr << "Invalid UL replay: " << error.what() << "\n";
            return 2;
        }
        results.open(results_path);
        if (!results) return 1;
        usb.enabled = false;
        core0.replay = core2.replay = dtd.replay = replay.get();
    }

    core0.axi_sock.bind(xbar.in_sock);
    core2.axi_sock.bind(xbar.in_sock);
    core2.irq_usb_rx(sig_irq_usb);
    core2.usb_rx_bank(sig_usb_bank);
    core2.irq1_dma1_done(sig_irq1_dma1);
    core2.irq2_dma2_done(sig_irq2_dma2);

    /* 7. Run Simulation & Export Perfetto Trace */
    if (replay) std::cout << "[U380 VP] UL replay " << replay->packets.size() << " packets"
                          << " | N45 chain=" << timing.dtd_us << " us | N22=" << timing.schedule;
    else std::cout << "[U380 VP] Running " << sim_us << " us | USB=" << usb_rate_mbps << " Mbps";
    std::cout << " | N45=" << n45_mhz << " MHz | N22=" << n22_mhz
              << " MHz | HyperRAM x16 32B R/W=" << ram.duration_ns(true, 32) << "/" << ram.duration_ns(false, 32)
              << " ns | stream=" << ram.stream_mb_s
              << " MB/s | DMA1 Out=" << dma1_outstand << "\n";

    if (bidi) {
        sc_core::sc_start();
        results.close();
        if (!results || bidi->completed != bidi->packets.size() || bidi->ul_submitted != bidi->ul_retired) {
            std::cerr << "Incomplete bidi replay at frame " << bidi->completed + 1 << "\n";
            return 1;
        }
    } else if (replay) {
        sc_core::sc_start();
        results.close();
        if (!results || replay->completed != replay->packets.size() ||
            replay->submitted != replay->retired) {
            std::cerr << "Incomplete replay at frame " << replay->completed + 1 << "\n";
            return 1;
        }
    } else {
        sc_core::sc_start(sim_us, sc_core::SC_US);
    }

    if (PerfettoTracer::instance().dump_json(trace_out)) {
        std::cout << "[U380 VP] Wrote " << PerfettoTracer::instance().size()
                  << " events to " << trace_out << " (open in https://ui.perfetto.dev)\n";
    } else {
        std::cerr << "[U380 VP] ERROR: Failed to write " << trace_out << "\n";
        return 1;
    }

    return 0;
}
