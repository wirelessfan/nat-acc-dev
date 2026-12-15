/**
 * @file n22_cmdq_host.hpp
 * @brief V0.9.8 VP++ SystemC host for verifying CmdRspDma1Tlm with real RV32EMAC firmware.
 */
#pragma once

#include "n22_cmdq_verify_abi.h"
#include "models/cmd_rsp_dma1_tlm.hpp"
#include <fstream>
#include <iostream>

namespace u380 {

struct FwCmdqIrqBridge : sc_core::sc_module {
    sc_core::sc_in<bool> irq_in;
    rv32::ISS& cpu;
    uint32_t irq_assert_cnt = 0;

    SC_HAS_PROCESS(FwCmdqIrqBridge);

    FwCmdqIrqBridge(sc_core::sc_module_name name, rv32::ISS& cpu_)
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

int run_n22_elf_cmdq_verify(const N22Boot& boot, const std::string& trace,
                            const std::string& out_json_path,
                            double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& /*sram*/,
                            sc_core::sc_signal<bool>& sig_irq1_dma1,
                            const CmdRspDma1Tlm* cmdq_dma1) {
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

    FwCmdqIrqBridge irq_bridge("fw_cmdq_irq_bridge", cpu);
    irq_bridge.irq_in(sig_irq1_dma1);
    local_bus.on_irq_ack = [&](uint32_t mask) {
        if ((mask & 1U) && !sig_irq1_dma1.read()) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    sc_core::sc_start(sim_us, sc_core::SC_US);
    PerfettoTracer::instance().dump_json(trace);

    const auto* ctrl = reinterpret_cast<const volatile n22_cmdq_verify_ctrl_t*>(dlm.raw_ptr());
    const bool finished = (ctrl->done_magic == N22_CMDQ_VERIFY_MAGIC);
    const bool all_pass = finished && (ctrl->pass_mask == CMDQ_PASS_ALL_MASK);

    nlohmann::json hw_metrics = nlohmann::json::object();
    if (cmdq_dma1) {
        const auto& m = cmdq_dma1->metrics();
        hw_metrics = {
            {"cmd_accepted", m.cmd_accepted},
            {"rsp_published", m.rsp_published},
            {"rsp_credit_stalls", m.rsp_credit_stalls},
            {"inflight_stalls", m.inflight_stalls},
            {"bad_opcode_cnt", m.bad_opcode_cnt},
            {"bad_desc_cnt", m.bad_desc_cnt},
            {"axi_err_cnt", m.axi_err_cnt},
            {"aborted_cnt", m.aborted_cnt},
            {"irq_wakeup_cnt", m.irq_wakeup_cnt},
            {"peak_inflight", m.peak_inflight},
            {"peak_rsp_depth", m.peak_rsp_depth},
            {"trace_count", m.traces.size()},
        };
    }

    nlohmann::json report = {
        {"finished", finished},
        {"all_pass", all_pass},
        {"pass_mask", uint32_t(ctrl->pass_mask)},
        {"fail_stage", uint32_t(ctrl->fail_stage)},
        {"fail_detail", uint32_t(ctrl->fail_detail)},
        {"abi_check_rc", int32_t(ctrl->abi_check_rc)},
        {"p2_csum_before_copy", uint32_t(ctrl->p2_csum_before_copy)},
        {"p2_prio_order_ok", uint32_t(ctrl->p2_prio_order_ok)},
        {"p3_csum_tests_passed", uint32_t(ctrl->p3_csum_tests_passed)},
        {"p4_cmds_completed", uint32_t(ctrl->p4_cmds_completed)},
        {"p4_max_unconsumed_rsp", uint32_t(ctrl->p4_max_unconsumed_rsp)},
        {"p5_wrap_completed", uint32_t(ctrl->p5_wrap_completed)},
        {"p6_wfi_immediate_ok", uint32_t(ctrl->p6_wfi_immediate_ok)},
        {"p6_wfi_already_pend_ok", uint32_t(ctrl->p6_wfi_already_pend_ok)},
        {"p6_wfi_coalesce_tail_ok", uint32_t(ctrl->p6_wfi_coalesce_tail_ok)},
        {"p6_irq_count", uint32_t(ctrl->p6_irq_count)},
        {"p7_bad_opcode_ok", uint32_t(ctrl->p7_bad_opcode_ok)},
        {"p7_bad_desc_ok", uint32_t(ctrl->p7_bad_desc_ok)},
        {"p7_axi_rw_err_ok", uint32_t(ctrl->p7_axi_rw_err_ok)},
        {"p7_quiesce_abort_ok", uint32_t(ctrl->p7_quiesce_abort_ok)},
        {"p7_rsp_write_fault_ok", uint32_t(ctrl->p7_rsp_write_fault_ok)},
        {"p8_pub_cycles_avg", uint32_t(ctrl->p8_pub_cycles_avg)},
        {"p8_reap_cycles_avg", uint32_t(ctrl->p8_reap_cycles_avg)},
        {"stack_used_bytes", uint32_t(ctrl->stack_used_bytes)},
        {"stack_free_bytes", uint32_t(ctrl->stack_free_bytes)},
        {"vp_irq_assert_cnt", irq_bridge.irq_assert_cnt},
        {"hw_metrics", hw_metrics},
        {"elapsed_us", sc_core::sc_time_stamp().to_seconds() * 1e6},
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << report.dump(2) << "\n";
    }

    std::cout << "[VP++ CMDQ Verify] finished=" << finished
              << " all_pass=" << all_pass
              << " pass_mask=0x" << std::hex << uint32_t(ctrl->pass_mask) << std::dec
              << " abi_rc=" << int32_t(ctrl->abi_check_rc)
              << " pub_cyc=" << uint32_t(ctrl->p8_pub_cycles_avg)
              << " reap_cyc=" << uint32_t(ctrl->p8_reap_cycles_avg)
              << " elapsed_us=" << (sc_core::sc_time_stamp().to_seconds() * 1e6) << "\n";
    return all_pass ? 0 : 1;
}

}  // namespace u380
