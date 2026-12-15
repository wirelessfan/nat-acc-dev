/**
 * @file n22_sched_host.hpp
 * @brief U380 VP SystemC host for verifying N22 QK/SRP 3-level preemptive single-stack RTC scheduler.
 */
#pragma once

#include "n22_sched_verify_abi.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <vector>

namespace u380 {

struct FwSchedVerifyHost : sc_core::sc_module {
    SimpleMemTlm& dlm;
    rv32::ISS& cpu;
    double period_ns;
    n22_sched_verify_ctrl_t* ctrl = nullptr;

    uint32_t vp_trap_count = 0U;
    uint32_t vp_trap_depth = 0U;
    uint32_t vp_trap_depth_max = 0U;
    std::vector<double> trap_enter_stack;
    double   vp_trap_max_ns = 0.0;
    double   vp_trap_total_ns = 0.0;
    bool     sim_done = false;

    SC_HAS_PROCESS(FwSchedVerifyHost);

    FwSchedVerifyHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_,
                      rv32::ISS& cpu_, double period_ns_)
        : sc_core::sc_module(name), dlm(dlm_), cpu(cpu_), period_ns(period_ns_) {
        ctrl = reinterpret_cast<n22_sched_verify_ctrl_t*>(dlm.raw_ptr());
        SC_THREAD(irq_injector_thread);
    }

    void handle_trap_enter(sc_core::sc_time ts) {
        vp_trap_count++;
        vp_trap_depth++;
        if (vp_trap_depth > vp_trap_depth_max) vp_trap_depth_max = vp_trap_depth;
        trap_enter_stack.push_back(ts.to_seconds() * 1e9);
    }

    void handle_trap_exit(sc_core::sc_time ts) {
        const double now_ns = ts.to_seconds() * 1e9;
        double enter_ns = now_ns;
        if (!trap_enter_stack.empty()) {
            enter_ns = trap_enter_stack.back();
            trap_enter_stack.pop_back();
        }
        const double dur_ns = std::max(0.0, now_ns - enter_ns);
        if (dur_ns > vp_trap_max_ns) vp_trap_max_ns = dur_ns;
        vp_trap_total_ns += dur_ns;
        PerfettoTracer::instance().add_span(TraceLane::N22_CORE2, "N22_TRAP_PREEMPT", "irq",
                                            enter_ns, dur_ns);
        if (vp_trap_depth > 0U) vp_trap_depth--;
    }

    void irq_injector_thread() {
        while (ctrl->fw_ready != N22_SCHED_VERIFY_MAGIC) {
            sc_core::wait(200.0, sc_core::SC_NS);
        }

        while (!sim_done && ctrl->done_magic != N22_SCHED_VERIFY_MAGIC) {
            uint32_t cmd = ctrl->vp_cmd;
            if (cmd == SCHED_VP_CMD_NONE) {
                sc_core::wait(100.0, sc_core::SC_NS);
                continue;
            }
            uint32_t arg0 = ctrl->vp_arg0;
            uint32_t arg1 = ctrl->vp_arg1;
            ctrl->vp_cmd = SCHED_VP_CMD_NONE;

            if (cmd == SCHED_VP_CMD_FIRE_MEI_DELAY) {
                if (arg0 > 0U) sc_core::wait(double(arg0), sc_core::SC_US);
                if (!sim_done) {
                    ctrl->vp_mei_injected = ctrl->vp_mei_injected + 1U;
                    cpu.trigger_external_interrupt(MachineMode);
                }
            } else if (cmd == SCHED_VP_CMD_FIRE_BOTH_SIMUL) {
                if (arg0 > 0U) sc_core::wait(double(arg0), sc_core::SC_US);
                if (!sim_done) {
                    ctrl->vp_mei_injected = ctrl->vp_mei_injected + 1U;
                    ctrl->vp_mti_injected = ctrl->vp_mti_injected + 1U;
                    cpu.trigger_external_interrupt(MachineMode);
                    cpu.trigger_timer_interrupt();
                }
            } else if (cmd == SCHED_VP_CMD_RACE_BURST) {
                uint32_t count = (arg0 > 0U) ? arg0 : 64U;
                double spacing_us = (arg1 > 0U) ? double(arg1) : 4.0;
                for (uint32_t i = 0U; i < count && !sim_done; ++i) {
                    double jitter_ns = double((i * 137U) % 500U);
                    sc_core::wait(spacing_us * 1000.0 + jitter_ns, sc_core::SC_NS);
                    if (sim_done) break;
                    while (ctrl->p3_isr_posts < i && !sim_done) {
                        sc_core::wait(100.0, sc_core::SC_NS);
                    }
                    ctrl->vp_mei_injected = ctrl->vp_mei_injected + 1U;
                    ctrl->vp_race_injected = ctrl->vp_race_injected + 1U;
                    cpu.trigger_external_interrupt(MachineMode);
                    if ((i & 7U) == 3U) {
                        ctrl->vp_mti_injected = ctrl->vp_mti_injected + 1U;
                        cpu.trigger_timer_interrupt();
                    }
                }
                while (ctrl->p3_isr_posts < count && !sim_done) {
                    sc_core::wait(100.0, sc_core::SC_NS);
                }
                ctrl->vp_race_done = 1U;
            } else if (cmd == SCHED_VP_CMD_FIRE_FSM_DONE) {
                if (arg0 > 0U) sc_core::wait(double(arg0), sc_core::SC_US);
                if (!sim_done) {
                    ctrl->vp_mei_injected = ctrl->vp_mei_injected + 1U;
                    cpu.trigger_external_interrupt(MachineMode);
                }
            }
        }
    }
};

int run_n22_elf_sched_verify(const N22Boot& boot, const std::string& trace,
                             const std::string& out_json_path,
                             double mhz, double sim_us,
                             AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& /*sram*/) {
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

    FwSchedVerifyHost host("fw_sched_verify_host", dlm, cpu, period_ns);
    instructions.on_trap_enter = [&](sc_core::sc_time ts) { host.handle_trap_enter(ts); };
    instructions.on_trap_exit  = [&](sc_core::sc_time ts) { host.handle_trap_exit(ts); };
    local_bus.on_irq_ack = [&](uint32_t mask) {
        if (mask & 1U) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    sc_core::sc_start(sim_us, sc_core::SC_US);
    host.sim_done = true;
    PerfettoTracer::instance().dump_json(trace);

    const auto* ctrl = reinterpret_cast<const volatile n22_sched_verify_ctrl_t*>(dlm.raw_ptr());
    const bool finished = (ctrl->done_magic == N22_SCHED_VERIFY_MAGIC);
    /* Hardware ISR nesting must stay 1 (non-nested), while VP trap-frame depth reaches >= 3
     * proving true QK/SRP nested task preemption (LOW -> MED -> HIGH -> ISR) on shared stack! */
    const bool all_pass = finished && (ctrl->pass_mask == 0x1FU) &&
                          (ctrl->irq_nest_max == 1U) && (host.vp_trap_depth_max >= 3U);

    nlohmann::json trace_arr = nlohmann::json::array();
    uint32_t tlen = std::min<uint32_t>(uint32_t(ctrl->trace_len), SCHED_TRACE_CAP);
    for (uint32_t i = 0U; i < tlen; ++i) {
        uint32_t w = ctrl->trace_buf[i];
        trace_arr.push_back({{"tag", w >> 24}, {"val", w & 0x00FFFFFFU}});
    }

    nlohmann::json report = {
        {"finished", finished},
        {"all_pass", all_pass},
        {"pass_mask", uint32_t(ctrl->pass_mask)},
        {"n22_mhz", mhz},
        {"elapsed_us", sc_core::sc_time_stamp().to_seconds() * 1e6},
        {"fetched", instructions.fetched},
        {"minstret", cpu.csrs.instret.reg.val},
        {"mcycle", cpu._compute_and_get_current_cycles()},
        {"phase1", {
            {"order_ok", uint32_t(ctrl->p1_order_ok)},
            {"bounded_slices", uint32_t(ctrl->p1_bounded_slices)},
        }},
        {"phase2", {
            {"low_sp", uint32_t(ctrl->p2_low_sp)},
            {"med_sp", uint32_t(ctrl->p2_med_sp)},
            {"high_sp", uint32_t(ctrl->p2_high_sp)},
            {"isr_sp", uint32_t(ctrl->p2_isr_sp)},
            {"nested_preempt_ok", uint32_t(ctrl->p2_nested_preempt_ok)},
            {"high_b_no_preempt_high_a", uint32_t(ctrl->p2_high_b_no_preempt_high_a)},
            {"lock_deferred_ok", uint32_t(ctrl->p2_lock_deferred_ok)},
            {"simul_both_handled", uint32_t(ctrl->p2_simul_both_handled)},
            {"mepc_regs_intact", uint32_t(ctrl->p2_mepc_regs_intact)},
        }},
        {"phase3", {
            {"vp_race_injected", uint32_t(ctrl->vp_race_injected)},
            {"isr_posts", uint32_t(ctrl->p3_isr_posts)},
            {"task_handled", uint32_t(ctrl->p3_task_handled)},
            {"wfi_entries", uint32_t(ctrl->p3_wfi_entries)},
            {"mti_handled", uint32_t(ctrl->p3_mti_handled)},
        }},
        {"phase4", {
            {"fsm_yields", uint32_t(ctrl->p4_fsm_yields)},
            {"fsm_resumes", uint32_t(ctrl->p4_fsm_resumes)},
            {"other_runs_while_waiting", uint32_t(ctrl->p4_other_runs_while_waiting)},
        }},
        {"phase5_stack", {
            {"stack_bottom", uint32_t(ctrl->stack_bottom)},
            {"stack_top", uint32_t(ctrl->stack_top)},
            {"stack_lowest_sp", uint32_t(ctrl->stack_lowest_sp)},
            {"stack_used_bytes", uint32_t(ctrl->stack_used_bytes)},
            {"stack_free_bytes", uint32_t(ctrl->stack_free_bytes)},
        }},
        {"telemetry", {
            {"prio_runs", {uint32_t(ctrl->prio_runs[0]), uint32_t(ctrl->prio_runs[1]), uint32_t(ctrl->prio_runs[2])}},
            {"irq_count_fw", uint32_t(ctrl->irq_count)},
            {"irq_nest_max_fw", uint32_t(ctrl->irq_nest_max)},
            {"irq_max_cycles_fw", uint32_t(ctrl->irq_max_cycles)},
            {"irq_preempt_posts_fw", uint32_t(ctrl->irq_preempt_posts)},
            {"preempt_depth_max_fw", uint32_t(ctrl->preempt_depth_max)},
            {"task_preemptions_fw", uint32_t(ctrl->task_preemptions)},
            {"worst_slice_cycles_fw", uint32_t(ctrl->worst_slice_cycles)},
            {"worst_slice_task_fw", uint32_t(ctrl->worst_slice_task)},
            {"total_dispatches_fw", uint32_t(ctrl->total_dispatches)},
            {"vp_trap_count", host.vp_trap_count},
            {"vp_trap_depth_max", host.vp_trap_depth_max},
            {"vp_trap_max_ns", host.vp_trap_max_ns},
            {"vp_trap_total_ns", host.vp_trap_total_ns},
        }},
        {"trace", trace_arr},
    };

    if (!out_json_path.empty()) {
        std::ofstream ofs(out_json_path);
        ofs << report.dump(2) << "\n";
    }

    std::cout << "[VP++ N22 QK/SRP Sched Verify] " << (all_pass ? "PASS" : "FAIL")
              << " pass_mask=0x" << std::hex << uint32_t(ctrl->pass_mask) << std::dec
              << " isr_nest=" << uint32_t(ctrl->irq_nest_max)
              << " preempt_depth=" << uint32_t(ctrl->preempt_depth_max)
              << " vp_trap_depth=" << host.vp_trap_depth_max
              << " stack_used=" << uint32_t(ctrl->stack_used_bytes) << "B"
              << " free=" << uint32_t(ctrl->stack_free_bytes) << "B\n";

    return all_pass ? 0 : 1;
}

} // namespace u380
