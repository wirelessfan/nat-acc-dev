#pragma once

#include <string>
#include <systemc>

namespace u380 {
class AxiXbarTlm;
class SimpleMemTlm;
class HyperRamTlm;
struct UlReplay;
struct BidiReplay;

struct N22Boot {
    std::string elf;
    std::string until_uart;
    bool target = false;
    bool trace_insns = false;
    int inject_dma2_err = -1;
};

int run_n22_elf(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram);

int run_n22_elf_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                       AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram, UlReplay& replay);

int run_n22_elf_bidi_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram, BidiReplay& bidi, sc_core::sc_event& bidi_ready);
}
