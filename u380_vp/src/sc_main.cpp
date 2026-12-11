/**
 * @file sc_main.cpp
 * @brief U380 5G NR RedCap MiFi — Top-Level SystemC / TLM-2.0 Virtual Platform Assembly.
 */

#include <systemc>
#include <cstdlib>
#include <iostream>
#include <string>

#include "u380_mem_map.hpp"
#include "perfetto_tracer.hpp"
#include "axi_xbar_tlm.hpp"
#include "hyperram_tlm.hpp"
#include "nat_dma1_tlm.hpp"
#include "dma2_sg_tlm.hpp"
#include "usb_rndis_tlm.hpp"
#include "sdio_wifi_tlm.hpp"
#include "cellular_dtd_tlm.hpp"
#include "core0_n45_stub.hpp"
#include "core2_n22_stub.hpp"

int sc_main(int argc, char* argv[]) {
    using namespace u380;

    double      sim_us         = 3000.0;
    double      latency_cyc    = 300.0;   /* Worst-case HyperRAM L @ 200 MHz = 1.5 us */
    double      dma2_bw_mb_s   = 200.0;   /* HyperRAM effective BW (200..250 MB/s) */
    double      usb_rate_mbps  = 110.0;   /* 5G NR RedCap UL 110 Mbps (set 220 for DL) */
    uint32_t    dma1_outstand  = NAT_CH1_AXI_OUTSTANDING;
    std::string trace_out      = "u380_trace.json";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--sim-us" && i + 1 < argc)        sim_us        = std::stod(argv[++i]);
        else if (arg == "--latency-cyc" && i + 1 < argc) latency_cyc = std::stod(argv[++i]);
        else if (arg == "--dma2-bw-mbps" && i + 1 < argc) dma2_bw_mb_s = std::stod(argv[++i]);
        else if (arg == "--usb-mbps" && i + 1 < argc) usb_rate_mbps = std::stod(argv[++i]);
        else if (arg == "--dma1-out" && i + 1 < argc) dma1_outstand = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--trace-out" && i + 1 < argc) trace_out    = argv[++i];
    }

    const double hyperram_lat_ns = latency_cyc * 5.0; /* 200 MHz -> 5 ns/cyc */

    /* 1. Instantiate Interconnect & Memories */
    AxiXbarTlm   xbar("axi_xbar");
    SimpleMemTlm n22_dlm("n22_dlm", N22_DLM_SIZE, 5.0, 1600.0, false);
    SimpleMemTlm onchip_sram("onchip_sram", ONCHIP_SRAM_SIZE, 20.0, 1200.0, false);
    SimpleMemTlm hyperram("hyperram", HYPERRAM_SIZE, hyperram_lat_ns, dma2_bw_mb_s, true);

    /* 2. Instantiate Peripherals */
    NatDma1Tlm     dma1("nat_dma1", dma1_outstand);
    Dma2SgTlm      dma2("dma2_sgdma", 256.0);
    UsbRndisTlm    usb("usb_rndis", usb_rate_mbps, 16384U);
    SdioWifiTlm    sdio("sdio_wifi");
    CellularDtdTlm dtd("cell_dtd");

    /* 3. Instantiate Cores (Swap with RISC-V VP++ ISS when running real ELF) */
    Core0N45Stub core0("core0_n45");
    Core2N22Stub core2("core2_n22", 200.0);

    /* 4. Bind Initiators -> AXI Crossbar */
    core0.axi_sock.bind(xbar.in_sock);
    core2.axi_sock.bind(xbar.in_sock);
    dma1.axi_sock.bind(xbar.in_sock);
    dma2.axi_sock.bind(xbar.in_sock);
    usb.axi_sock.bind(xbar.in_sock);
    sdio.axi_sock.bind(xbar.in_sock);
    dtd.axi_sock.bind(xbar.in_sock);

    /* 5. Bind AXI Crossbar -> Targets & Register Address Routes */
    xbar.out_sock.bind(n22_dlm.target_sock);     xbar.add_route(N22_DLM_BASE, N22_DLM_SIZE, 0);
    xbar.out_sock.bind(onchip_sram.target_sock); xbar.add_route(ONCHIP_SRAM_BASE, ONCHIP_SRAM_SIZE, 1);
    xbar.out_sock.bind(hyperram.target_sock);    xbar.add_route(HYPERRAM_BASE, HYPERRAM_SIZE, 2);
    xbar.out_sock.bind(dma1.cfg_sock);           xbar.add_route(DMA1_NAT_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 3);
    xbar.out_sock.bind(dma2.cfg_sock);           xbar.add_route(DMA2_SG_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 4);
    xbar.out_sock.bind(sdio.cfg_sock);           xbar.add_route(SDIO_WIFI_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 5);
    xbar.out_sock.bind(dtd.cfg_sock);            xbar.add_route(CELL_DTD_MMIO_BASE, MMIO_REG_WINDOW_SIZE, 6);

    /* 6. Bind IRQ Signals */
    sc_core::sc_signal<bool>     sig_irq_usb("sig_irq_usb");
    sc_core::sc_signal<uint32_t> sig_usb_bank("sig_usb_bank");
    sc_core::sc_signal<bool>     sig_irq1_dma1("sig_irq1_dma1");
    sc_core::sc_signal<bool>     sig_irq2_dma2("sig_irq2_dma2");
    sc_core::sc_signal<bool>     sig_irq_sdio("sig_irq_sdio");
    sc_core::sc_signal<bool>     sig_irq_dtd("sig_irq_dtd");

    usb.irq_rx(sig_irq_usb);       core2.irq_usb_rx(sig_irq_usb);
    usb.rx_bank_out(sig_usb_bank); core2.usb_rx_bank(sig_usb_bank);
    dma1.irq_done(sig_irq1_dma1);  core2.irq1_dma1_done(sig_irq1_dma1);
    dma2.irq_done(sig_irq2_dma2);  core2.irq2_dma2_done(sig_irq2_dma2);
    sdio.irq_rx(sig_irq_sdio);
    dtd.irq_dl_rx(sig_irq_dtd);

    /* 7. Run Simulation & Export Perfetto Trace */
    std::cout << "[U380 VP] Running " << sim_us << " us | HyperRAM L=" << latency_cyc
              << " cyc (" << hyperram_lat_ns << " ns) | BW=" << dma2_bw_mb_s
              << " MB/s | USB=" << usb_rate_mbps << " Mbps | DMA1 Out=" << dma1_outstand << "\n";

    sc_core::sc_start(sim_us, sc_core::SC_US);

    if (PerfettoTracer::instance().dump_json(trace_out)) {
        std::cout << "[U380 VP] Wrote " << PerfettoTracer::instance().size()
                  << " events to " << trace_out << " (open in https://ui.perfetto.dev)\n";
    } else {
        std::cerr << "[U380 VP] ERROR: Failed to write " << trace_out << "\n";
        return 1;
    }

    return 0;
}
