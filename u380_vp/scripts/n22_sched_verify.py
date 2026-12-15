"""V0.9.7 VP++ N22 3-Level RTC Scheduler, 1-Level ISR Preemption & T1-T3 Integration Verification (Suite 19)."""
import argparse
import ipaddress
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "scripts"))
from build_vp import build, n22_toolchain  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402
from n22_sdio_replay import (  # noqa: E402
    DP_PORT_PURE_L3,
    DP_PORT_USB_RNDIS,
    DP_PORT_WIFI_SDIO,
    WAN_IP_STR,
    encode_wan_port,
    generate_traffic_scenario,
    run_vp_sdio,
    tcp_packet,
)


def parse_stack_usage(su_path: Path) -> dict[str, int]:
    """Parse GCC -fstack-usage (.su) file into {func_name: frame_bytes}."""
    usage: dict[str, int] = {}
    if not su_path.is_file():
        return usage
    for line in su_path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.strip().split("\t")
        if len(parts) >= 2:
            func = parts[0].split(":")[-1]
            try:
                usage[func] = max(usage.get(func, 0), int(parts[1]))
            except ValueError:
                pass
    return usage


def su_max(usage: dict[str, int], base: str) -> int:
    """Return max stack frame among exact symbol and GCC clone suffixes (.constprop/.isra/.part)."""
    prefix = base + "."
    return max((v for k, v in usage.items() if k == base or k.startswith(prefix)), default=0)


def compile_fw_with_su(work: Path, src_c: str, tag: str, opt: str) -> tuple[Path, dict[str, int]]:
    compiler, base_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    obj_s = work / f"start_{tag}_{opt}.o"
    obj_c = work / f"{tag}_{opt}.o"
    elf = work / f"{tag}_{opt}.elf"

    safe_flags = ["-msmall-data-limit=0", "-mno-relax", "-mno-save-restore"]
    subprocess.run(
        [compiler, *base_flags, *safe_flags, f"-{opt}", "-c", str(fw_dir / "n22_ul_start.S"), "-o", str(obj_s)],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}", "-ffreestanding", "-Wall", "-Wextra", "-Werror",
            "-fstack-usage", f"-I{inc_dir}",
            "-c", str(fw_dir / src_c), "-o", str(obj_c),
        ],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}",
            "-Wl,-T", str(fw_dir / "n22_ul_fw.ld"), "-Wl,--gc-sections", "-Wl,--no-relax",
            str(obj_s), str(obj_c), "-o", str(elf),
        ],
        check=True,
    )
    return elf, parse_stack_usage(obj_c.with_suffix(".su"))


def verify_trace_preemption_sequence(trace: list[dict]) -> None:
    """Assert Phase 2 trace shows strict-LIFO 4-level preemption & peer non-preemption:
    LOW_B(5) -> ISR(7) -> MED_B(3) -> ISR(7) -> HIGH_A_B(1) -> ISR(7) ->
    HIGH_A_E(2) -> HIGH_B_B(11) -> HIGH_B_E(12) -> MED_E(4) ->
    [lock test: ISR(7) -> HIGH_A_B(1) -> HIGH_A_E(2)] -> LOW_E(6)."""
    p2_tags = [ev["tag"] for ev in trace if ev["val"] == 2]
    expected_prefix = [5, 7, 3, 7, 1, 7, 2, 11, 12, 4, 7, 1, 2, 6]
    if p2_tags[:len(expected_prefix)] != expected_prefix:
        raise AssertionError(
            f"Phase 2 QK/SRP preemption trace mismatch: got prefix {p2_tags[:16]}, expected {expected_prefix}"
        )


def run_19a_opt(vp_bin: Path, opt: str) -> dict:
    with TemporaryDirectory(prefix=f"u380_sched_19a_{opt}_") as td:
        work = Path(td)
        elf, su = compile_fw_with_su(work, "n22_sched_test_fw.c", "sched_test", opt)
        g7 = audit_elf_gate_g7(elf)
        if not g7["gate_g7_ok"]:
            raise AssertionError(f"Gate G7 failed for sched_test_fw -{opt}: {g7}")

        out_json = work / f"sched_{opt}.json"
        trace_json = work / f"trace_{opt}.json"
        cmd = [
            str(vp_bin),
            "--elf", str(elf),
            "--profile", "natacc_target",
            "--sched-verify-out", str(out_json),
            "--trace-out", str(trace_json),
            "--sim-us", "5000",
            "--n22-mhz", "200",
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0 or not out_json.is_file():
            raise AssertionError(
                f"VP sched verify failed (-{opt}, rc={res.returncode}):\n{res.stdout}\n{res.stderr}"
            )
        rep = json.loads(out_json.read_text(encoding="utf-8"))

        assert rep["finished"] and rep["all_pass"], f"all_pass=False (-{opt}): {rep}"
        assert rep["pass_mask"] == 0x1F, f"pass_mask=0x{rep['pass_mask']:x} (-{opt})"

        p1 = rep["phase1"]
        assert p1["order_ok"] == 1 and p1["bounded_slices"] == 3, f"Phase 1 fail: {p1}"

        p2 = rep["phase2"]
        st = rep["phase5_stack"]
        assert p2["nested_preempt_ok"] == 1, f"Phase 2 nested LIFO preemption fail: {p2}"
        assert p2["high_b_no_preempt_high_a"] == 1, f"Phase 2 peer HIGH_B preempted HIGH_A: {p2}"
        assert p2["lock_deferred_ok"] == 1, f"Phase 2 sched_lock deferral fail: {p2}"
        assert p2["simul_both_handled"] == 1, f"Phase 2 simultaneous MEI+MTI fail: {p2}"
        assert p2["mepc_regs_intact"] == 1, f"Phase 2 register/mepc integrity fail: {p2}"
        assert st["stack_bottom"] < p2["isr_sp"] < p2["high_sp"] < p2["med_sp"] < p2["low_sp"] < st["stack_top"], (
            f"Shared downward stack invariant violated: bot=0x{st['stack_bottom']:x} "
            f"isr=0x{p2['isr_sp']:x} high=0x{p2['high_sp']:x} med=0x{p2['med_sp']:x} "
            f"low=0x{p2['low_sp']:x} top=0x{st['stack_top']:x}"
        )
        verify_trace_preemption_sequence(rep["trace"])

        p3 = rep["phase3"]
        assert p3["vp_race_injected"] == 64, f"Phase 3 injected={p3['vp_race_injected']}"
        assert p3["isr_posts"] == 64 and p3["task_handled"] == 64, f"Phase 3 wakeup loss: {p3}"
        assert p3["wfi_entries"] > 0, f"Phase 3 WFI not entered: {p3}"
        assert p3["mti_handled"] > 0, f"Phase 3 MTI not handled: {p3}"

        p4 = rep["phase4"]
        assert p4["fsm_yields"] == 1 and p4["fsm_resumes"] == 1, f"Phase 4 FSM fail: {p4}"
        assert p4["other_runs_while_waiting"] > 0, f"Phase 4 blocking spin detected: {p4}"

        tel = rep["telemetry"]
        assert tel["irq_nest_max_fw"] == 1, f"Hardware ISR non-nested invariant violated: {tel}"
        assert tel["preempt_depth_max_fw"] >= 3 and tel["vp_trap_depth_max"] >= 3, (
            f"Expected 3-level nested task preemption (LOW->MED->HIGH->ISR): {tel}"
        )
        assert tel["task_preemptions_fw"] >= 3, f"Expected >=3 task preemptions: {tel}"

        # Static bound for 3-level nested LIFO preemption: main + LOW + MED + HIGH + 3*(64B trap + act/tail) + ISR
        act_su_19a = su_max(su, "n22_sched_activate_locked") + su_max(su, "n22_sched_irq_tail")
        nested_su = (
            su_max(su, "main")
            + su_max(su, "n22_sched_run_once")
            + su_max(su, "task_low")
            + su_max(su, "task_med")
            + su_max(su, "task_high_a")
            + 3 * (64 + act_su_19a)
            + su_max(su, "n22_irq_handler")
            + 128
        )
        assert st["stack_used_bytes"] >= 192 and st["stack_free_bytes"] >= 2048, f"Stack watermark fail: {st}"
        assert st["stack_used_bytes"] <= nested_su + 192, (
            f"Runtime stack ({st['stack_used_bytes']}B) exceeded nested static bound ({nested_su}B): su={su}"
        )

        print(
            f"[19A PASS -{opt}] P1-P5=0x{rep['pass_mask']:x} | "
            f"shared_sp(down): low=0x{p2['low_sp']:x} > med=0x{p2['med_sp']:x} > high=0x{p2['high_sp']:x} > isr=0x{p2['isr_sp']:x} | "
            f"used={st['stack_used_bytes']}B free={st['stack_free_bytes']}B | "
            f"isr_nest={tel['irq_nest_max_fw']} preempt_depth(fw/vp)={tel['preempt_depth_max_fw']}/{tel['vp_trap_depth_max']} "
            f"preempts={tel['task_preemptions_fw']} irq_max={tel['irq_max_cycles_fw']}cyc | "
            f"race={p3['task_handled']}/{p3['vp_race_injected']} wfi={p3['wfi_entries']} | "
            f"fsm_other={p4['other_runs_while_waiting']} | G7 ILM={g7['ilm_bytes']}B"
        )
        return {"report": rep, "stack_usage": su, "gate_g7": g7}


def run_19b_opt(vp_bin: Path, opt: str) -> None:
    """Verify n22_sdio_fw.c RTC scheduler integration, T1-T3 throughput/P99/P99.9, stack watermark & -fstack-usage."""
    with TemporaryDirectory(prefix=f"u380_sched_19b_{opt}_") as td:
        work = Path(td)
        elf, su = compile_fw_with_su(work, "n22_sdio_fw.c", "n22_sdio_fw", opt)
        g7 = audit_elf_gate_g7(elf)
        assert g7["gate_g7_ok"], f"Gate G7 failed for n22_sdio_fw -{opt}: {g7}"

        top_su = sorted(su.items(), key=lambda kv: kv[1], reverse=True)[:5]
        trap_frame = 64  # _n22_trap_entry saves 10 caller-saved regs + mepc + mstatus (64 B)
        act_su = su_max(su, "n22_sched_activate_locked") + su_max(su, "n22_sched_irq_tail")
        assert su_max(su, "n22_sched_activate_locked") > 0, (
            f"19B (-{opt}) failed to resolve n22_sched_activate_locked (or GCC clone) in .su: {sorted(su.keys())}"
        )
        main_su = su_max(su, "main") + su_max(su, "n22_sched_run_once")
        low_su = su_max(su, "sdi1_task_low_diag") + su_max(su, "sdi1_sync_sched_telemetry")
        med_su = (
            su_max(su, "sdi1_task_med_ul")
            + su_max(su, "step_ul_aggregate")
            + su_max(su, "ul_process_l3_and_dtd")
            + su_max(su, "sw_cache_insert")
        )
        high_su = (
            su_max(su, "sdi1_task_high_dl")
            + su_max(su, "process_dl_batch")
            + max(
                su_max(su, "finalize_sdio_tx"),
                su_max(su, "finalize_usb_tx"),
                su_max(su, "dl_punt_frame"),
                su_max(su, "tx_builder_init"),
                su_max(su, "dl_push_consumed"),
                su_max(su, "drain_ctrl_inv_ring") + su_max(su, "static_cache_refresh"),
            )
        )
        isr_su = trap_frame + su_max(su, "n22_irq_handler")
        # Conservative 3-level QK/SRP nested upper bound: main -> LOW -> trap+act -> MED -> trap+act -> HIGH -> ISR
        static_stack_bound = (
            main_su + low_su + (trap_frame + act_su) + med_su + (trap_frame + act_su) + high_su + isr_su
        )
        assert static_stack_bound < g7["stack_headroom_bytes"], (
            f"Static QK/SRP nested stack bound ({static_stack_bound}B) exceeds Gate G7 headroom ({g7['stack_headroom_bytes']}B)"
        )

        # T1 (1u/8f), T2 (4u/32f), T3 (16u/128f) regression under real IRQ + 1ms tick
        tiers = [
            ("T1", 1, 8,   180.0, 800.0),
            ("T2", 4, 32,  140.0, 250.0),
            ("T3", 16, 128, 100.0, 250.0),
        ]
        for prof_name, n_users, n_fl, min_mbps, max_p99_us in tiers:
            sc = generate_traffic_scenario(
                prof_name, [DP_PORT_WIFI_SDIO] * n_users, agg_window_us=50.0,
                n_flows=n_fl, duration_ms=4.0, sdio_chip_profile=1, sec_hdr_len=8,
            )
            res = run_vp_sdio(
                vp_bin, elf, sc, work, f"19b_{prof_name}_{opt}",
                irq_mode="irq", sim_us=40000.0, tick_us=1000.0, bg_cycles=0,
            )
            fc = res["fw_counters"]
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"], (
                f"19B {prof_name} (-{opt}) lifecycle/count fail"
            )
            assert res["unclosed_tx_reqs"] == 0 and not res["hostid_err"] and not res["tx_slot_err"]
            assert fc["fw_sched_high_runs"] > 0 and fc["fw_sched_med_runs"] > 0 and fc["fw_sched_low_runs"] > 0, (
                f"19B {prof_name} (-{opt}) missing priority tier runs: {fc}"
            )
            assert fc["fw_sched_irq_nest_max"] == 1, (
                f"19B {prof_name} (-{opt}) non-nested ISR violated: {fc['fw_sched_irq_nest_max']}"
            )
            assert 64 <= fc["fw_sched_stack_used_bytes"] <= static_stack_bound and fc["fw_sched_stack_free_bytes"] >= 2048, (
                f"19B {prof_name} (-{opt}) stack watermark out of bounds: "
                f"used={fc['fw_sched_stack_used_bytes']}B bound={static_stack_bound}B free={fc['fw_sched_stack_free_bytes']}B"
            )
            assert 0 < fc["fw_sched_irq_max_cyc"] < 2000, (
                f"19B {prof_name} (-{opt}) irq_max_cyc out of bounds: {fc['fw_sched_irq_max_cyc']}"
            )
            assert res["egress_total_mbps"] >= min_mbps, (
                f"19B {prof_name} (-{opt}) throughput regression: {res['egress_total_mbps']:.2f} < {min_mbps}"
            )
            assert res["dl_e2e_p99_us"] <= max_p99_us, (
                f"19B {prof_name} (-{opt}) DL P99 regression: {res['dl_e2e_p99_us']:.1f} > {max_p99_us}"
            )
            pc = res["phase_cycles_per_frame"]
            phase_sum = pc["unwrap"] + pc["nat"] + pc["encap"] + pc["dma"] + pc["sched"] + pc["isr"]
            phase_err = abs(phase_sum - pc["total"])
            assert phase_err < 0.05, (
                f"19B {prof_name} (-{opt}) phase conservation violated: sum={phase_sum:.3f} vs total={pc['total']:.3f}"
            )
            p999 = res.get("dl_e2e_p999_us", res["dl_e2e_p99_us"])
            print(
                f"[19B PASS -{opt} {prof_name}] {res['egress_total_mbps']:.2f} Mbps "
                f"dl_p99={res['dl_e2e_p99_us']:.1f}us dl_p999={p999:.1f}us headroom={res['cpu_headroom_pct']:.1f}% | "
                f"prio(H/M/L)={fc['fw_sched_high_runs']}/{fc['fw_sched_med_runs']}/{fc['fw_sched_low_runs']} "
                f"nest={fc['fw_sched_irq_nest_max']} irq_max={fc['fw_sched_irq_max_cyc']}cyc "
                f"worst_slice={fc['fw_sched_worst_slice_cyc']}cyc | "
                f"stack_used={fc['fw_sched_stack_used_bytes']}B/{static_stack_bound}B free={fc['fw_sched_stack_free_bytes']}B "
                f"(top_su={top_su[:3]})"
            )

        # Mixed USB+SDIO phase conservation guard (covers shutdown-while-active flush under -O2 & -Os)
        sc_mix = generate_traffic_scenario(
            "T1", [DP_PORT_USB_RNDIS] * 5 + [DP_PORT_WIFI_SDIO] * 3,
            agg_window_us=125.0, n_flows=16, duration_ms=4.0, sdio_chip_profile=0,
        )
        sc_mix["dma2_mode"] = 1
        res_mix = run_vp_sdio(
            vp_bin, elf, sc_mix, work, f"19b_mix_{opt}",
            irq_mode="irq", sim_us=40000.0, tick_us=1000.0, bg_cycles=0,
        )
        assert res_mix["lifecycle_ok"] and res_mix["ul_count_ok"] and res_mix["dl_count_ok"]
        pcm = res_mix["phase_cycles_per_frame"]
        phase_err_mix = abs((pcm["unwrap"] + pcm["nat"] + pcm["encap"] + pcm["dma"] + pcm["sched"] + pcm["isr"]) - pcm["total"])
        assert phase_err_mix < 0.05, (
            f"19B MIX (-{opt}) phase conservation violated: err={phase_err_mix:.4f} cyc/frame ({pcm})"
        )

        # Tail-WFI busy-time exclusion guard: tight SDIO credits force credit-wait WFI while preempting
        sc_cr = generate_traffic_scenario(
            "T2", [DP_PORT_WIFI_SDIO] * 4,
            agg_window_us=50.0, n_flows=16, duration_ms=4.0, sdio_chip_profile=1,
        )
        sc_cr["sdio_init_credits"] = 4
        sc_cr["sdio_cfm_us"] = 400.0
        assert sc_cr["sdio_cfm_us"] == 400.0
        res_cr = run_vp_sdio(
            vp_bin, elf, sc_cr, work, f"19b_tailwfi_{opt}",
            irq_mode="irq", sim_us=40000.0, tick_us=1000.0, bg_cycles=0,
        )
        assert res_cr["lifecycle_ok"] and res_cr["ul_count_ok"] and res_cr["dl_count_ok"]
        assert res_cr["fw_sdio_credit_wait_us"] > 5000.0, (
            f"19B TAIL-WFI (-{opt}) 400us cfm delay did not engage: wait={res_cr['fw_sdio_credit_wait_us']:.1f}us"
        )
        assert res_cr["fw_counters"]["fw_sdio_credit_stalls"] >= 30, (
            f"19B TAIL-WFI (-{opt}) expected heavy credit stalls under 400us cfm: {res_cr['fw_counters']['fw_sdio_credit_stalls']}"
        )
        pcc = res_cr["phase_cycles_per_frame"]
        phase_err_cr = abs((pcc["unwrap"] + pcc["nat"] + pcc["encap"] + pcc["dma"] + pcc["sched"] + pcc["isr"]) - pcc["total"])
        assert phase_err_cr < 0.05, (
            f"19B TAIL-WFI (-{opt}) phase conservation violated: err={phase_err_cr:.4f} cyc/frame ({pcc})"
        )
        assert res_cr["cpu_headroom_pct"] > 20.0, (
            f"19B TAIL-WFI (-{opt}) WFI sleep leaked into CPU busy: headroom={res_cr['cpu_headroom_pct']:.1f}%"
        )

        # Control-plane invalidation vs concurrent DL arrival ordering guard (3 ports x 4 deltas + sibling cache-hit)
        inv_cases = 0
        for port in (DP_PORT_PURE_L3, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO):
            for delta in (0.0, 0.1, 0.5, 1.0):
                sc_inv = generate_traffic_scenario("T2", [port], 50.0, n_flows=1, duration_ms=1.0)
                fl = sc_inv["flows"][0]
                pkt = tcp_packet(
                    str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                    WAN_IP_STR, encode_wan_port(fl["idx"], 0), bytes([0x77]) * 100,
                )
                sc_inv.update(
                    ul_aggregates=[], static_rules=[],
                    dl_batches=[
                        dict(batch_id=i, arrival_us=t, first_frame_id=100 + i, now_tick=1, l3_hex=[pkt.hex()])
                        for i, t in enumerate((10.0, 100.0, 200.0 + delta))
                    ],
                    ctrl_events=[dict(time_us=200.0, type="flow_evict", idx=fl["idx"])],
                )
                res_inv = run_vp_sdio(
                    vp_bin, elf, sc_inv, work, f"19b_inv_{opt}_p{port}_{delta}",
                    irq_mode="irq", sim_us=10000.0,
                )
                acts = {x["frame_id"]: x["action_code"] for x in res_inv["frame_completions"]}
                assert (
                    res_inv["lifecycle_ok"]
                    and acts.get(100) == 6
                    and acts.get(101) == 7
                    and acts.get(102) == 15
                    and res_inv["dl_fwd_frames"] == 2
                    and res_inv["fw_counters"]["fw_ctrl_inv_processed"] == 1
                ), (
                    f"19B INV-ORDER (-{opt} port={port} delta={delta}us) fail: "
                    f"acts={acts} fwd={res_inv['dl_fwd_frames']} inv={res_inv['fw_counters']['fw_ctrl_inv_processed']}"
                )
                inv_cases += 1

        # Sibling flow unaffected by targeted flow_evict must retain SW-cache hit (7)
        sc_sib = generate_traffic_scenario("T2", [DP_PORT_WIFI_SDIO], 50.0, n_flows=2, duration_ms=1.0)
        fl0, fl1 = sc_sib["flows"][0], sc_sib["flows"][1]
        pkt0 = tcp_packet(
            str(ipaddress.IPv4Address(fl0["remote_ip"])), fl0["remote_port"],
            WAN_IP_STR, encode_wan_port(fl0["idx"], 0), bytes([0x77]) * 100,
        )
        pkt1 = tcp_packet(
            str(ipaddress.IPv4Address(fl1["remote_ip"])), fl1["remote_port"],
            WAN_IP_STR, encode_wan_port(fl1["idx"], 0), bytes([0x88]) * 100,
        )
        sc_sib.update(
            ul_aggregates=[], static_rules=[],
            dl_batches=[
                dict(batch_id=0, arrival_us=10.0, first_frame_id=200, now_tick=1, l3_hex=[pkt0.hex(), pkt1.hex()]),
                dict(batch_id=1, arrival_us=100.0, first_frame_id=202, now_tick=1, l3_hex=[pkt0.hex(), pkt1.hex()]),
                dict(batch_id=2, arrival_us=200.1, first_frame_id=204, now_tick=1, l3_hex=[pkt0.hex(), pkt1.hex()]),
            ],
            ctrl_events=[dict(time_us=200.0, type="flow_evict", idx=fl0["idx"])],
        )
        res_sib = run_vp_sdio(
            vp_bin, elf, sc_sib, work, f"19b_inv_sib_{opt}",
            irq_mode="irq", sim_us=10000.0,
        )
        sacts = {x["frame_id"]: x["action_code"] for x in res_sib["frame_completions"]}
        assert (
            res_sib["lifecycle_ok"]
            and sacts.get(200) == 6 and sacts.get(201) == 6
            and sacts.get(202) == 7 and sacts.get(203) == 7
            and sacts.get(204) == 15 and sacts.get(205) == 7
            and res_sib["dl_fwd_frames"] == 5
            and res_sib["fw_counters"]["fw_ctrl_inv_processed"] == 1
        ), f"19B INV-SIBLING (-{opt}) fail: acts={sacts} fwd={res_sib['dl_fwd_frames']}"

        print(
            f"[19B PASS -{opt} GUARDS] MIX phase_err={phase_err_mix:.4f} | "
            f"TAIL-WFI cfm={sc_cr['sdio_cfm_us']:.0f}us stalls={res_cr['fw_counters']['fw_sdio_credit_stalls']} "
            f"credit_wait={res_cr['fw_sdio_credit_wait_us']:.1f}us "
            f"cpu_busy={res_cr['cpu_busy_us']:.1f}us headroom={res_cr['cpu_headroom_pct']:.1f}% "
            f"phase_err={phase_err_cr:.4f} | INV-ORDER={inv_cases}/{inv_cases}+sibling | "
            f"act_su={act_su}B bound={static_stack_bound}B"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["all", "19a", "19b"], default="all")
    parser.add_argument("--opt", choices=["O2", "Os", "both"], default="both")
    args = parser.parse_args()

    vp_bin = build(with_vpp=True)
    opts = ["O2", "Os"] if args.opt == "both" else [args.opt]
    for opt in opts:
        if args.mode in ("all", "19a"):
            run_19a_opt(vp_bin, opt)
        if args.mode in ("all", "19b"):
            run_19b_opt(vp_bin, opt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
