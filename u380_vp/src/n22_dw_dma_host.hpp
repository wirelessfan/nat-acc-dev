/**
 * @file n22_dw_dma_host.hpp
 * @brief V0.9.8 Step 4: VP++ SystemC host for verifying native DwAxiDmacTlm
 *        and two-phase Prepare/Kick driver with real RV32EMAC firmware (Q10/Q11).
 */
#pragma once

#include "n22_dw_dma_verify_abi.h"
#include "models/dw_axi_dmac_tlm.hpp"
#include <fstream>
#include <iostream>

namespace u380 {

struct FwDwIrqBridge : sc_core::sc_module {
    sc_core::sc_in<bool> irq_in;
    rv32::ISS& cpu;
    uint32_t irq_assert_cnt = 0;

    SC_HAS_PROCESS(FwDwIrqBridge);

    FwDwIrqBridge(sc_core::sc_module_name name, rv32::ISS& cpu_)
        : sc_core::sc_module(name), irq_in("irq_in"), cpu(cpu_) {
        SC_METHOD(on_irq);
        sensitive << irq_in;
        dont_initialize();
    }

    void on_irq() {
        if (irq_in.read()) {
            irq_assert_cnt++;
            cpu.trigger_external_interrupt(MachineMode);
        } else {
            cpu.clear_external_interrupt(MachineMode);
        }
    }
};

int run_n22_elf_dw_verify(const N22Boot& boot, const std::string& trace,
                          const std::string& out_json_path,
                          double mhz, double sim_us,
                          AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& /*sram*/,
                          HyperRamTlm& /*hyperram*/,
                          sc_core::sc_signal<bool>& sig_irq2_dma2,
                          const DwAxiDmacTlm* dw_dma2) {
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
    cpu.block_on_wfi(true);
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);

    FwDwIrqBridge irq_bridge("fw_dw_irq_bridge", cpu);
    irq_bridge.irq_in(sig_irq2_dma2);
    local_bus.on_irq_ack = [&](uint32_t mask) {
        if ((mask & 1U) && !sig_irq2_dma2.read()) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    sc_core::sc_start(sim_us, sc_core::SC_US);
    PerfettoTracer::instance().dump_json(trace);

    const auto* ctrl = reinterpret_cast<const volatile n22_dw_verify_ctrl_t*>(dlm.raw_ptr());
    const bool finished = (ctrl->done_magic == N22_DW_VERIFY_MAGIC);
    const bool all_pass = finished && (ctrl->pass_mask == DW_PASS_ALL_MASK);

    nlohmann::json ch_json = nlohmann::json::array();
    if (dw_dma2) {
        const auto& ms = dw_dma2->chan_metrics();
        for (size_t i = 0; i < ms.size(); ++i) {
            ch_json.push_back({
                {"ch", i},
                {"xfers_done", ms[i].xfers_done},
                {"lli_fetched", ms[i].lli_fetched},
                {"err_cnt", ms[i].err_cnt},
                {"abort_cnt", ms[i].abort_cnt},
                {"bytes_moved", ms[i].bytes_moved},
                {"last_done_ns", ms[i].last_done_ns},
            });
        }
    }

    nlohmann::json report = {
        {"finished", finished},
        {"all_pass", all_pass},
        {"pass_mask", uint32_t(ctrl->pass_mask)},
        {"fail_stage", uint32_t(ctrl->fail_stage)},
        {"fail_detail", uint32_t(ctrl->fail_detail)},
        {"osr_cfg_detected", uint32_t(ctrl->osr_cfg_detected)},
        {"cfg2_encode_ok", uint32_t(ctrl->cfg2_encode_ok)},
        {"busy_reject_ok", uint32_t(ctrl->busy_reject_ok)},
        {"prep_cycles_avg", uint32_t(ctrl->prep_cycles_avg)},
        {"kick_cycles_avg", uint32_t(ctrl->kick_cycles_avg)},
        {"reap_cycles_avg", uint32_t(ctrl->reap_cycles_avg)},
        {"unaligned_cases_ok", uint32_t(ctrl->unaligned_cases_ok)},
        {"guard_bytes_intact", uint32_t(ctrl->guard_bytes_intact)},
        {"legacy_sg_llis_used", uint32_t(ctrl->legacy_sg_llis_used)},
        {"concurrent_ok", uint32_t(ctrl->concurrent_ok)},
        {"src_err_isolated_ok", uint32_t(ctrl->src_err_isolated_ok)},
        {"dst_err_isolated_ok", uint32_t(ctrl->dst_err_isolated_ok)},
        {"abort_quiesced_ok", uint32_t(ctrl->abort_quiesced_ok)},
        {"abort_no_trailing_wr", uint32_t(ctrl->abort_no_trailing_wr)},
        {"abort_reuse_ok", uint32_t(ctrl->abort_reuse_ok)},
        {"wfi_irq_count", uint32_t(ctrl->wfi_irq_count)},
        {"stack_used_bytes", uint32_t(ctrl->stack_used_bytes)},
        {"stack_free_bytes", uint32_t(ctrl->stack_free_bytes)},
        {"vp_irq_assert_cnt", irq_bridge.irq_assert_cnt},
        {"channels", ch_json},
        {"elapsed_us", sc_core::sc_time_stamp().to_seconds() * 1e6},
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << report.dump(2) << "\n";
    }

    std::cout << "[VP++ DW DMA2 Verify] finished=" << finished
              << " all_pass=" << all_pass
              << " pass_mask=0x" << std::hex << uint32_t(ctrl->pass_mask) << std::dec
              << " prep_cyc=" << uint32_t(ctrl->prep_cycles_avg)
              << " kick_cyc=" << uint32_t(ctrl->kick_cycles_avg)
              << " reap_cyc=" << uint32_t(ctrl->reap_cycles_avg)
              << " elapsed_us=" << (sc_core::sc_time_stamp().to_seconds() * 1e6) << "\n";
    return all_pass ? 0 : 1;
}

}  // namespace u380
