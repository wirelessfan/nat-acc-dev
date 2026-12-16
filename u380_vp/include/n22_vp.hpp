#pragma once

#include <cstdint>
#include <string>
#include <systemc>

namespace u380 {
class AxiXbarTlm;
class SimpleMemTlm;
class HyperRamTlm;
struct UlReplay;
struct BidiReplay;
class CellularDtdTlm;
class CmdRspDma1Tlm;
class Dma2SgTlm;
class DwAxiDmacTlm;

struct N22Boot {
    std::string elf;
    std::string until_uart;
    bool target = false;
    bool cmdq_profile = false;
    bool dw_dma2_profile = false;
    bool trace_insns = false;
    int inject_dma2_err = -1;
    std::string irq_mode = "poll"; /* poll | wfi | irq */
    double tick_us = 0.0;          /* periodic timer IRQ interval in us (0 = disabled) */
    uint32_t bg_cycles = 0;        /* simulated RTOS background work cycles per timer tick */
    std::string dw_profile_out;    /* optional zero-perturbation DW cost profile JSON (OFF when empty) */
    std::string resume_profile_out; /* optional zero-perturbation P2 resume-latency JSON (OFF when empty) */
    uint32_t resume_profile_cap = 65536U;
};

int run_n22_elf(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram);

int run_n22_elf_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                       AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram, UlReplay& replay);

int run_n22_elf_bidi_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram, BidiReplay& bidi, sc_core::sc_event& bidi_ready);

int run_n22_elf_rndis_replay(const N22Boot& boot, const std::string& trace,
                             const std::string& scenario_path, const std::string& out_json_path,
                             double mhz, double sim_us,
                             AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                             HyperRamTlm& hyperram, CellularDtdTlm& dtd);

int run_n22_elf_sdio_replay(const N22Boot& boot, const std::string& trace,
                            const std::string& scenario_path, const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram, CellularDtdTlm& dtd,
                            const sc_core::sc_signal<bool>* sig_irq1_dma1 = nullptr,
                            const CmdRspDma1Tlm* cmdq_dma1 = nullptr,
                            const sc_core::sc_signal<bool>* sig_irq2_dma2 = nullptr,
                            const DwAxiDmacTlm* dw_dma2 = nullptr);

int run_n22_elf_sched_verify(const N22Boot& boot, const std::string& trace,
                             const std::string& out_json_path,
                             double mhz, double sim_us,
                             AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram);

int run_n22_elf_cmdq_verify(const N22Boot& boot, const std::string& trace,
                            const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            sc_core::sc_signal<bool>& sig_irq1_dma1,
                            const CmdRspDma1Tlm* cmdq_dma1);

int run_n22_elf_pipe_verify(const N22Boot& boot, const std::string& trace,
                            const std::string& scenario, const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram,
                            sc_core::sc_signal<bool>& sig_irq1_dma1,
                            sc_core::sc_signal<bool>& sig_irq2_dma2,
                            const CmdRspDma1Tlm* cmdq_dma1,
                            const Dma2SgTlm* dma2_sg);

int run_n22_elf_dw_verify(const N22Boot& boot, const std::string& trace,
                          const std::string& out_json_path,
                          double mhz, double sim_us,
                          AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                          HyperRamTlm& hyperram,
                          sc_core::sc_signal<bool>& sig_irq2_dma2,
                          const DwAxiDmacTlm* dw_dma2);
}
