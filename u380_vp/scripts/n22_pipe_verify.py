"""V0.9.8 Step 3 Fixed Packet Context Pool, Non-Blocking CMD/RSP Pipeline & HOL Guard (Suite 21)."""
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
import n22_sdio_replay as sdio_replay  # noqa: E402
from sdio_models import decode_sdio_tx_adma_aggregate  # noqa: E402
from rndis_models import decode_rndis_rx_aggregate  # noqa: E402

ACT_FWD_HIT    = 1
ACT_FWD_MISS   = 2
ACT_PUNT_STALE = 3
ACT_PUNT_FAULT = 4


def parse_stack_usage(su_path: Path) -> dict[str, int]:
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


def compile_pipe_fw(work: Path, opt: str) -> tuple[Path, dict[str, int]]:
    compiler, base_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    obj_s = work / f"start_pipe_{opt}.o"
    obj_c = work / f"n22_pipe_fw_{opt}.o"
    elf = work / f"n22_pipe_fw_{opt}.elf"

    safe_flags = ["-msmall-data-limit=0", "-mno-relax", "-mno-save-restore"]
    subprocess.run(
        [compiler, *base_flags, *safe_flags, f"-{opt}", "-c",
         str(fw_dir / "n22_ul_start.S"), "-o", str(obj_s)],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}",
            "-ffreestanding", "-Wall", "-Wextra", "-Werror",
            "-fstack-usage", f"-I{inc_dir}",
            "-c", str(fw_dir / "n22_pipe_fw.c"), "-o", str(obj_c),
        ],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}",
            "-Wl,-T", str(fw_dir / "n22_ul_fw.ld"),
            "-Wl,--gc-sections", "-Wl,--no-relax",
            str(obj_s), str(obj_c), "-o", str(elf),
        ],
        check=True,
    )
    return elf, parse_stack_usage(obj_c.with_suffix(".su"))


def run_pipe_scenario(
    vp_bin: Path,
    elf: Path,
    work: Path,
    tag: str,
    scenario: str,
    copy_delay_us: float = 20.0,
    sim_us: float = 2500.0,
) -> dict:
    out_json = work / f"pipe_{tag}_{scenario}.json"
    trace_json = work / f"pipe_{tag}_{scenario}_trace.json"
    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", "natacc_cmdq",
        "--irq-mode", "irq",
        "--tick-us", "0",
        "--sim-us", str(sim_us),
        "--cmdq-max-inflight", "4",
        "--cmdq-copy-delay-us", str(copy_delay_us),
        "--pipe-scenario", scenario,
        "--pipe-verify-out", str(out_json),
        "--trace-out", str(trace_json),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise AssertionError(
            f"Pipe scenario {scenario} ({tag}) failed rc={res.returncode}\n"
            f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}"
        )
    return json.loads(out_json.read_text(encoding="utf-8"))


def check_resource_closure(r: dict, label: str) -> None:
    assert r["finished"] is True, f"{label}: did not finish"
    assert r["all_bytes_ok"] is True, f"{label}: byte mismatch"
    assert r["zero_ghost_egress"] is True, f"{label}: ghost egress detected"
    assert r["dma1_busy_wait_cycles"] == 0, f"{label}: non-zero busy wait"
    assert r["free_ctx_end"] == 16, f"{label}: ctx leak free_ctx_end={r['free_ctx_end']}"
    assert r["free_entry_slots_end"] == 16, f"{label}: entry slot leak {r['free_entry_slots_end']}"
    assert r["inflight_end"] == 0, f"{label}: inflight leak {r['inflight_end']}"
    assert r["src_slots_unreclaimed"] == 0, f"{label}: src slot leak {r['src_slots_unreclaimed']}"
    assert r["stack_used_bytes"] > 0 and r["stack_free_bytes"] >= 16384, (
        f"{label}: stack budget {r['stack_used_bytes']}/{r['stack_free_bytes']}"
    )


def run_hol_guard(vp_bin: Path, work: Path, opt: str) -> dict:
    sdio_elf = sdio_replay.build_sdio_fw(work, opt=opt)
    sc = sdio_replay.generate_traffic_scenario("T2", [2, 1], 50, n_flows=2, duration_ms=1)
    sc.update(ul_aggregates=[], dl_batches=[], sdio_init_credits=3, sdio_reserved_credits=2, sdio_cfm_us=1000)
    pkts = []
    for i, fi in enumerate((0, 0, 0, 0, 1)):
        f = sc["flows"][fi]
        p = sdio_replay.tcp_packet(
            str(ipaddress.IPv4Address(f["remote_ip"])),
            f["remote_port"],
            sdio_replay.WAN_IP_STR,
            sdio_replay.encode_wan_port(f["idx"], 0),
            bytes([80 + i]) * 257,
        )
        pkts.append(p)
    sc["dl_batches"].append(
        dict(batch_id=0, arrival_us=10, first_frame_id=100, now_tick=1, l3_hex=[p.hex() for p in pkts[:4]])
    )
    sc["dl_batches"].append(
        dict(batch_id=1, arrival_us=100, first_frame_id=200, now_tick=1, l3_hex=[pkts[4].hex()])
    )
    r = sdio_replay.run_vp_sdio(
        vp_bin, sdio_elf, sc, work, f"hol_guard_{opt}", irq_mode="irq", tick_us=1000, sim_us=20000
    )
    assert r["lifecycle_ok"] and r["dl_count_ok"], f"HOL-{opt}: lifecycle/count failed: {r}"
    seen = []
    for tx in r["tx_completions"]:
        wire = bytes.fromhex(tx["wire_hex"])
        if tx["egress_port"] == 2:
            seen.extend(f.l3_bytes for f in decode_sdio_tx_adma_aggregate(wire).frames)
        elif tx["egress_port"] == 1:
            seen.extend(f.l3_bytes for f in decode_rndis_rx_aggregate(wire).frames)
    expected = [
        sdio_replay.expected_dnat(
            p,
            str(ipaddress.IPv4Address(sc["flows"][0 if i < 4 else 1]["lan_ip"])),
            sc["flows"][0 if i < 4 else 1]["lan_port"],
        )
        for i, p in enumerate(pkts)
    ]
    assert sorted(seen) == sorted(expected), f"HOL-{opt}: byte-exact NAT verification failed"
    usb_p99 = float(r["dl_usb_e2e_p99_us"])
    assert usb_p99 < 100.0, f"HOL-{opt}: USB E2E p99 {usb_p99:.3f} us >= 100 us threshold!"
    assert r["fw_counters"]["fw_sdio_credit_stalls"] >= 1
    assert r["fw_counters"]["fw_sched_fsm_yields"] >= 1
    return {
        "usb_e2e_p99_us": usb_p99,
        "yields": r["fw_counters"]["fw_sched_fsm_yields"],
        "credit_stalls": r["fw_counters"]["fw_sdio_credit_stalls"],
    }


def verify_opt(vp_bin: Path, work: Path, opt: str) -> dict:
    elf, su = compile_pipe_fw(work, opt)
    g7 = audit_elf_gate_g7(elf)
    assert g7["gate_g7_ok"], f"Gate G7 failed for n22_pipe_fw (-{opt}): {g7}"

    # 1. Q1: Miss/Hit non-blocking pipeline (B & C egress strictly before A's t_rsp_ready)
    q1 = run_pipe_scenario(vp_bin, elf, work, opt, "q1", copy_delay_us=20.0)
    check_resource_closure(q1, f"Q1-{opt}")
    pkts_q1 = {p["pkt_id"]: p for p in q1["packets"]}
    assert pkts_q1[0]["is_warmup"] and pkts_q1[1]["is_warmup"], "Warmup packets must be tagged"
    pkt_a, pkt_b, pkt_c = pkts_q1[2], pkts_q1[3], pkts_q1[4]
    assert not pkt_a["is_warmup"] and not pkt_b["is_warmup"] and not pkt_c["is_warmup"]
    assert pkt_a["action"] == ACT_FWD_MISS, f"Q1-{opt}: A expected FWD_MISS, got {pkt_a}"
    assert pkt_b["action"] == ACT_FWD_HIT, f"Q1-{opt}: B expected FWD_HIT, got {pkt_b}"
    assert pkt_c["action"] == ACT_FWD_HIT, f"Q1-{opt}: C expected FWD_HIT, got {pkt_c}"
    assert pkt_a["t_rsp_ready_ns"] > 0 and pkt_a["t_egress_ns"] > pkt_a["t_rsp_ready_ns"]
    assert 0 < pkt_b["t_egress_ns"] < pkt_a["t_rsp_ready_ns"], (
        f"Q1-{opt}: B egress {pkt_b['t_egress_ns']} ns not < A rsp_ready {pkt_a['t_rsp_ready_ns']} ns"
    )
    assert 0 < pkt_c["t_egress_ns"] < pkt_a["t_rsp_ready_ns"], (
        f"Q1-{opt}: C egress {pkt_c['t_egress_ns']} ns not < A rsp_ready {pkt_a['t_rsp_ready_ns']} ns"
    )
    assert q1["fsm_yields"] >= 1

    # 2. Q2: All-miss burst > 16-slot ctx pool + same-entry dedup + per-flow order + backpressure
    q2 = run_pipe_scenario(vp_bin, elf, work, opt, "q2", copy_delay_us=10.0)
    check_resource_closure(q2, f"Q2-{opt}")
    assert len(q2["packets"]) == 24
    assert q2["dma1_dedup_hits"] >= 5, f"Q2-{opt}: expected dedup>=5, got {q2['dma1_dedup_hits']}"
    assert q2["backpressure_stalls"] >= 1, f"Q2-{opt}: expected backpressure stalls"
    assert q2["peak_active_ctx"] == 16, f"Q2-{opt}: expected peak_active_ctx=16, got {q2['peak_active_ctx']}"
    pkts_q2 = {p["pkt_id"]: p for p in q2["packets"]}
    for flow_ids in ([0, 1, 2, 3], [4, 5, 6]):
        eg_times = [pkts_q2[pid]["t_egress_ns"] for pid in flow_ids]
        assert all(eg_times[i] < eg_times[i + 1] for i in range(len(eg_times) - 1)), (
            f"Q2-{opt}: same-flow order violated for {flow_ids}: {eg_times}"
        )

    # 3. Q6: Mid-flight control invalidation -> stale RSP rejected, sibling flow remains cache HIT
    q6 = run_pipe_scenario(vp_bin, elf, work, opt, "q6", copy_delay_us=20.0)
    check_resource_closure(q6, f"Q6-{opt}")
    pkts_q6 = {p["pkt_id"]: p for p in q6["packets"]}
    assert pkts_q6[2]["action"] == ACT_PUNT_STALE and pkts_q6[2]["egress_untouched"], (
        f"Q6-{opt}: in-flight evicted A must be PUNT_STALE with untouched egress: {pkts_q6[2]}"
    )
    assert pkts_q6[3]["action"] == ACT_FWD_HIT and pkts_q6[3]["bytes_ok"], (
        f"Q6-{opt}: unaffected sibling B must stay cache HIT: {pkts_q6[3]}"
    )
    assert pkts_q6[4]["action"] == ACT_PUNT_STALE and pkts_q6[4]["egress_untouched"], (
        f"Q6-{opt}: follow-up A must NOT hit cache (stale RSP must not be filled): {pkts_q6[4]}"
    )
    assert q6["stale_rsp_rejected"] >= 2

    # 4. Q7: Busy-mode polling + idle arm->fence->recheck->WFI with tick=0
    q7 = run_pipe_scenario(vp_bin, elf, work, opt, "q7", copy_delay_us=10.0)
    check_resource_closure(q7, f"Q7-{opt}")
    assert q7["wfi_count"] >= 2, f"Q7-{opt}: expected >=2 WFI sleeps (init + tail), got {q7['wfi_count']}"
    assert q7["irq_arm_count"] >= 2, f"Q7-{opt}: expected >=2 IRQ_ARM idle entries"
    assert q7["irq_count"] >= 2, f"Q7-{opt}: expected >=2 IRQ wakeups"

    # 5. Fault & Resource Closure: failed entry fetch -> zero ghost egress + 100% reclaim
    qf = run_pipe_scenario(vp_bin, elf, work, opt, "fault", copy_delay_us=5.0)
    check_resource_closure(qf, f"FAULT-{opt}")
    pkts_qf = {p["pkt_id"]: p for p in qf["packets"]}
    assert pkts_qf[0]["action"] == ACT_PUNT_FAULT and pkts_qf[0]["egress_untouched"]
    assert pkts_qf[2]["action"] == ACT_PUNT_FAULT and pkts_qf[2]["egress_untouched"]
    assert pkts_qf[1]["action"] == ACT_FWD_MISS and pkts_qf[1]["bytes_ok"]
    assert pkts_qf[3]["action"] == ACT_FWD_MISS and pkts_qf[3]["bytes_ok"]
    assert qf["fault_punts"] == 2

    # 6. HOL Cross-Egress Isolation Guard (USB E2E < 100 us under ~3 ms SDIO credit wait)
    hol = run_hol_guard(vp_bin, work, opt)

    print(
        f"[Suite 21 -{opt}] PASS | "
        f"Q1: B={pkt_b['t_egress_ns']/1e3:.2f}us C={pkt_c['t_egress_ns']/1e3:.2f}us < A_rsp={pkt_a['t_rsp_ready_ns']/1e3:.2f}us | "
        f"Q2: 24pkts dedup={q2['dma1_dedup_hits']} bp={q2['backpressure_stalls']} | "
        f"Q6: stale_rej={q6['stale_rsp_rejected']} sib_hit=OK | "
        f"Q7: wfi={q7['wfi_count']} arm={q7['irq_arm_count']} | "
        f"HOL: usb_e2e={hol['usb_e2e_p99_us']:.2f}us (<100us) | "
        f"G7: ilm={g7['ilm_bytes']}B stack={q2['stack_used_bytes']}B max_su={max(su.values(), default=0)}B"
    )
    return {
        "opt": opt,
        "g7": g7,
        "q1": {"a_rsp_ns": pkt_a["t_rsp_ready_ns"], "b_egress_ns": pkt_b["t_egress_ns"], "c_egress_ns": pkt_c["t_egress_ns"]},
        "q2": {"dedup": q2["dma1_dedup_hits"], "bp": q2["backpressure_stalls"], "peak_ctx": q2["peak_active_ctx"]},
        "q6": {"stale_rej": q6["stale_rsp_rejected"]},
        "q7": {"wfi": q7["wfi_count"], "irq_arm": q7["irq_arm_count"]},
        "fault": {"fault_punts": qf["fault_punts"]},
        "hol": hol,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="V0.9.8 Step 3 Fixed Packet Context Pipeline Verification (Suite 21)")
    parser.add_argument("--report-out", default="")
    args = parser.parse_args()

    vp_bin = build(with_vpp=True)
    with TemporaryDirectory(prefix="u380_pipe_verify_") as td:
        work = Path(td)
        results = [verify_opt(vp_bin, work, opt) for opt in ("O2", "Os")]

    if args.report_out:
        Path(args.report_out).write_text(json.dumps({"results": results}, indent=2) + "\n", encoding="utf-8")

    print("V0.9.8 Step 3 Packet Context Pipeline & HOL Isolation Verification PASSED (-O2 & -Os)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
