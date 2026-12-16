#!/usr/bin/env python3
"""V0.9.8 P1 Task 1: Zero-perturbation CMDQ high-miss cost breakdown profiler.

Runs the exact same unmodified SDIO ELF and frozen Stage 3 scenario JSON across
natacc_target / natacc_cmdq / natacc_cmdq_dw and -O2 / -Os using the VP's
OFF-by-default `--dw-profile` instrumentation hook, calibrates probe-ON vs
probe-OFF full-JSON equality (zero perturbation), audits Gate G7, and breaks
down high-miss CPU cost into:
  - Phase cycles (`cyc_nat`, `cyc_sched`, `cyc_nat + cyc_sched`, `cyc_dma`, `cyc_total`)
  - Subtracted CMDQ overhead estimate (`cmdq - target`, explicitly labeled as estimate)
  - Exact CMDQ MMIO reads/writes per register (`CMD_PROD`, `CMD_CONS`, `RSP_PROD`, `RSP_CONS`, `DOORBELL`, `IRQ_ARM`, etc.)
  - DLM accesses by region (`cmd_ring`, `rsp_ring`, `pkt_ctx`, `eslots`) and phase (`NAT`, `SCHED`, `DMA`)
  - Function-level cycle attribution (total / NAT / SCHED / DMA) via ELF symbol table (`nm -S`)
"""

from __future__ import annotations

import argparse
import bisect
import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = ROOT.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tools"))

from build_vp import build as build_vp_bin  # noqa: E402
from n22_sdio_replay import build_sdio_fw  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402
from v098_dw_cost_profile import (  # noqa: E402
    load_elf_symbols,
    map_pc_to_funcs,
    run_vp_profile,
)
from v098_stage3_eval import (  # noqa: E402
    ALL_OPTS,
    ALL_PROFILES,
    build_case_registry,
    get_compiler_info,
    sha256_file,
)

DEFAULT_CASES = (
    "t4_256f_miss",
    "cache_scale_512f",
    "sustain_t4_256f_100ms",
    "t4_297b_125us",
    "t1_delay_ack",
    "t2_mixed_4u32f",
    "micro_ctrl_inv_same_flow_order",
)

CMDQ_REGS = {
    0x00: "ID",
    0x04: "ABI_VER",
    0x08: "CAP",
    0x0C: "CTRL",
    0x10: "STATUS",
    0x14: "QUEUE_EPOCH",
    0x18: "CMD_BASE",
    0x1C: "CMD_LOG2_DEPTH",
    0x20: "CMD_PROD",
    0x24: "CMD_CONS",
    0x28: "RSP_BASE",
    0x2C: "RSP_LOG2_DEPTH",
    0x30: "RSP_PROD",
    0x34: "RSP_CONS",
    0x38: "DOORBELL",
    0x3C: "IRQ_STATUS",
    0x40: "IRQ_ENABLE",
    0x44: "IRQ_ACK",
    0x48: "IRQ_ARM",
    0x4C: "IRQ_THRESHOLD",
    0x50: "IRQ_TIMEOUT_CYC",
    0x54: "MAX_INFLIGHT",
    0x58: "FAULT_STATUS",
    0x5C: "FAULT_COOKIE",
}


def map_pc_nat_sched(
    pc_ns_profile: list[list[Any]], syms: list[tuple[int, int, str]]
) -> dict[str, dict[str, float]]:
    starts = [s[0] for s in syms]
    agg: dict[str, dict[str, float]] = defaultdict(
        lambda: {"nat_cyc": 0.0, "sched_cyc": 0.0}
    )
    for pc, ncyc, scyc in pc_ns_profile:
        idx = bisect.bisect_right(starts, pc) - 1
        name = "<unknown>"
        if idx >= 0 and syms[idx][0] <= pc < syms[idx][1]:
            name = syms[idx][2]
        agg[name]["nat_cyc"] += float(ncyc)
        agg[name]["sched_cyc"] += float(scyc)
    return dict(agg)


def summarize_run(
    res: dict[str, Any],
    prof: dict[str, Any],
    syms: list[tuple[int, int, str]],
) -> dict[str, Any]:
    frames = max(1, int(prof["frames_total"]))
    func_map = map_pc_to_funcs(prof["pc_profile"], syms)
    ns_map = map_pc_nat_sched(prof.get("pc_nat_sched_profile", []), syms)

    top_funcs = []
    for name, st in sorted(func_map.items(), key=lambda kv: kv[1]["cyc"], reverse=True)[:18]:
        ns = ns_map.get(name, {"nat_cyc": 0.0, "sched_cyc": 0.0})
        top_funcs.append(
            {
                "func": name,
                "cyc_per_frame": round(st["cyc"] / frames, 2),
                "nat_cyc_per_frame": round(ns["nat_cyc"] / frames, 2),
                "sched_cyc_per_frame": round(ns["sched_cyc"] / frames, 2),
                "dma_cyc_per_frame": round(st["dma_cyc"] / frames, 2),
                "insns_per_frame": round(st["insns"] / frames, 2),
            }
        )

    cmdq_regs_named: dict[str, dict[str, Any]] = {}
    for hex_off, st in prof.get("cmdq_mmio", {}).get("by_reg", {}).items():
        off = int(hex_off, 16)
        rname = CMDQ_REGS.get(off, f"REG_{hex_off}")
        cmdq_regs_named[rname] = {
            "reads": int(st["reads"]),
            "writes": int(st["writes"]),
            "reads_per_frame": round(st["reads"] / frames, 3),
            "writes_per_frame": round(st["writes"] / frames, 3),
            "read_cyc_per_frame": round(st["read_cyc"] / frames, 2),
            "write_cyc_per_frame": round(st["write_cyc"] / frames, 2),
        }

    pc_pf = res.get("phase_cycles_per_frame", {})
    fc = res.get("fw_counters", {})
    cyc_nat = float(pc_pf.get("nat", 0.0))
    cyc_sched = float(pc_pf.get("sched", 0.0))
    cyc_dma = float(pc_pf.get("dma", 0.0))
    cyc_tot = float(pc_pf.get("total", 0.0))
    dlm = prof.get("dlm", {})
    cm = prof.get("cmdq_mmio", {})

    submitted = int(fc.get("fw_cmdq_submitted", 0))
    reaped = int(fc.get("fw_cmdq_reaped", 0))
    rsp_prod_reads = cmdq_regs_named.get("RSP_PROD", {}).get("reads", 0)
    rsp_cons_writes = cmdq_regs_named.get("RSP_CONS", {}).get("writes", 0)

    return {
        "frames_total": frames,
        "egress_total_mbps": round(float(res.get("egress_total_mbps", 0.0)), 3),
        "cpu_util_pct": round(float(res.get("cpu_util_pct", 0.0)), 2),
        "dl_e2e_p99_us": round(float(res.get("dl_e2e_p99_us", 0.0)), 2),
        "cyc_nat_per_frame": round(cyc_nat, 2),
        "cyc_sched_per_frame": round(cyc_sched, 2),
        "cyc_nat_sched_per_frame": round(cyc_nat + cyc_sched, 2),
        "cyc_dma_per_frame": round(cyc_dma, 2),
        "cyc_total_per_frame": round(cyc_tot, 2),
        "cmdq_submitted": submitted,
        "cmdq_reaped": reaped,
        "cmdq_dedup_hits": int(fc.get("fw_cmdq_dedup_hits", 0)),
        "cmdq_peak_ctx": int(fc.get("fw_cmdq_peak_ctx", 0)),
        "cmdq_mmio_reads_per_frame": round(float(cm.get("reads", 0)) / frames, 3),
        "cmdq_mmio_writes_per_frame": round(float(cm.get("writes", 0)) / frames, 3),
        "cmdq_mmio_cyc_per_frame": round((float(cm.get("read_cyc", 0.0)) + float(cm.get("write_cyc", 0.0))) / frames, 2),
        "cmdq_rsp_poll_empty_est": max(0, int(rsp_prod_reads) - int(rsp_cons_writes)),
        "cmdq_rsp_poll_empty_est_note": "Estimated as max(0, RSP_PROD_reads - RSP_CONS_writes); includes both empty reaps and has_rsp checks.",
        "cmdq_mmio_by_reg": cmdq_regs_named,
        "dlm_nat_reads_per_frame": round(float(dlm.get("reads_nat", 0)) / frames, 2),
        "dlm_nat_writes_per_frame": round(float(dlm.get("writes_nat", 0)) / frames, 2),
        "dlm_sched_reads_per_frame": round(float(dlm.get("reads_sched", 0)) / frames, 2),
        "dlm_sched_writes_per_frame": round(float(dlm.get("writes_sched", 0)) / frames, 2),
        "dlm_cmd_ring_rw_per_frame": [
            round(float(dlm.get("cmd_ring_reads", 0)) / frames, 2),
            round(float(dlm.get("cmd_ring_writes", 0)) / frames, 2),
        ],
        "dlm_rsp_ring_rw_per_frame": [
            round(float(dlm.get("rsp_ring_reads", 0)) / frames, 2),
            round(float(dlm.get("rsp_ring_writes", 0)) / frames, 2),
        ],
        "dlm_pkt_ctx_rw_per_frame": [
            round(float(dlm.get("pkt_ctx_reads", 0)) / frames, 2),
            round(float(dlm.get("pkt_ctx_writes", 0)) / frames, 2),
        ],
        "dlm_eslots_rw_per_frame": [
            round(float(dlm.get("eslots_reads", 0)) / frames, 2),
            round(float(dlm.get("eslots_writes", 0)) / frames, 2),
        ],
        "fence_total_per_frame": round(float(prof["fence"]["total_cnt"]) / frames, 2),
        "top_funcs": top_funcs,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Zero-perturbation CMDQ high-miss cost profiler")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "build" / "cmdq_cost_profile")
    ap.add_argument("--cases", type=str, default=",".join(DEFAULT_CASES))
    ap.add_argument("--opts", type=str, default=",".join(ALL_OPTS))
    ap.add_argument("--profiles", type=str, default=",".join(ALL_PROFILES))
    args = ap.parse_args()

    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    raw_dir = out_dir / "raw"
    raw_dir.mkdir(parents=True, exist_ok=True)

    vp_bin = Path(build_vp_bin(with_vpp=True))
    compiler_info = get_compiler_info()
    git_rev = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"], cwd=REPO_ROOT, text=True).strip()

    opts = [o.strip() for o in args.opts.split(",") if o.strip()]
    profiles = [p.strip() for p in args.profiles.split(",") if p.strip()]
    wanted_cases = [c.strip() for c in args.cases.split(",") if c.strip()]

    elfs: dict[str, Path] = {}
    syms_by_opt: dict[str, list[tuple[int, int, str]]] = {}
    gate_g7: dict[str, Any] = {}
    for opt in opts:
        elf_dir = out_dir / f"elf_{opt}"
        elf_dir.mkdir(parents=True, exist_ok=True)
        elf = Path(build_sdio_fw(elf_dir, opt=opt))
        elfs[opt] = elf
        syms_by_opt[opt] = load_elf_symbols(elf)
        gate_g7[opt] = audit_elf_gate_g7(elf)

    reg = {c.case_id: c for c in build_case_registry()}
    scen_dir = out_dir / "scenarios"
    scen_dir.mkdir(parents=True, exist_ok=True)
    scen_paths: dict[str, Path] = {}
    for cid in wanted_cases:
        if cid not in reg:
            raise ValueError(f"Unknown Stage 3 case: {cid}")
        sc = reg[cid]
        sp = scen_dir / f"{cid}.json"
        sp.write_text(json.dumps(sc.builder(), indent=2), encoding="utf-8")
        scen_paths[cid] = sp

    # Full-JSON zero-perturbation calibration (probe OFF vs ON)
    cal_case = "t4_256f_miss" if "t4_256f_miss" in scen_paths else wanted_cases[0]
    cal_sc = reg[cal_case]
    cal_results: dict[str, Any] = {}
    for opt in opts:
        off_j = raw_dir / f"cal_{cal_case}_{opt}_off.json"
        on_j = raw_dir / f"cal_{cal_case}_{opt}_on.json"
        on_p = raw_dir / f"cal_{cal_case}_{opt}_prof.json"
        res_off = run_vp_profile(
            vp_bin, elfs[opt], scen_paths[cal_case], off_j, None,
            "natacc_cmdq_dw", cal_sc.sim_us, cal_sc.irq_mode,
            cal_sc.tick_us, cal_sc.cmdq_max_inflight, cal_sc.cmdq_copy_delay_us,
        )
        res_on = run_vp_profile(
            vp_bin, elfs[opt], scen_paths[cal_case], on_j, on_p,
            "natacc_cmdq_dw", cal_sc.sim_us, cal_sc.irq_mode,
            cal_sc.tick_us, cal_sc.cmdq_max_inflight, cal_sc.cmdq_copy_delay_us,
        )
        full_exact = (res_on == res_off)
        diff_keys = sorted(
            k for k in set(res_on.keys()) | set(res_off.keys()) if res_on.get(k) != res_off.get(k)
        )
        cal_results[opt] = {
            "case_id": cal_case,
            "full_json_identical": full_exact,
            "diff_keys": diff_keys,
            "zero_perturbation": full_exact,
        }

    runs: dict[str, dict[str, dict[str, Any]]] = {}
    for cid in wanted_cases:
        sc = reg[cid]
        runs[cid] = {}
        for opt in opts:
            runs[cid][opt] = {}
            for prof_name in profiles:
                if prof_name not in sc.profiles:
                    continue
                oj = raw_dir / f"{cid}_{opt}_{prof_name}.json"
                pj = raw_dir / f"{cid}_{opt}_{prof_name}_prof.json"
                res = run_vp_profile(
                    vp_bin, elfs[opt], scen_paths[cid], oj, pj,
                    prof_name, sc.sim_us, sc.irq_mode,
                    sc.tick_us, sc.cmdq_max_inflight, sc.cmdq_copy_delay_us,
                )
                prof = json.loads(pj.read_text(encoding="utf-8"))
                runs[cid][opt][prof_name] = summarize_run(res, prof, syms_by_opt[opt])

    deltas: dict[str, dict[str, Any]] = {}
    for cid in wanted_cases:
        deltas[cid] = {}
        for opt in opts:
            row = runs[cid][opt]
            if "natacc_target" in row and "natacc_cmdq" in row:
                t = row["natacc_target"]
                c = row["natacc_cmdq"]
                d: dict[str, Any] = {
                    "note": "Subtracted estimate (natacc_cmdq - natacc_target) on identical scenario & ELF.",
                    "d_nat_sched_cyc_est": round(c["cyc_nat_sched_per_frame"] - t["cyc_nat_sched_per_frame"], 2),
                    "d_nat_cyc_est": round(c["cyc_nat_per_frame"] - t["cyc_nat_per_frame"], 2),
                    "d_sched_cyc_est": round(c["cyc_sched_per_frame"] - t["cyc_sched_per_frame"], 2),
                    "d_dma_cyc_est": round(c["cyc_dma_per_frame"] - t["cyc_dma_per_frame"], 2),
                    "d_total_cyc_est": round(c["cyc_total_per_frame"] - t["cyc_total_per_frame"], 2),
                    "d_mbps": round(c["egress_total_mbps"] - t["egress_total_mbps"], 2),
                }
                if "natacc_cmdq_dw" in row:
                    dw = row["natacc_cmdq_dw"]
                    d["dw_nat_sched_cyc"] = dw["cyc_nat_sched_per_frame"]
                    d["dw_total_cyc"] = dw["cyc_total_per_frame"]
                    d["dw_mbps"] = dw["egress_total_mbps"]
                deltas[cid][opt] = d

    all_cal_ok = all(v["zero_perturbation"] for v in cal_results.values())
    all_g7_ok = all(bool(v.get("gate_g7_ok", False)) for v in gate_g7.values())

    report = {
        "meta": {
            "git_rev": git_rev,
            "vp_sha256": sha256_file(vp_bin),
            "compiler": compiler_info,
            "elf_sha256": {opt: sha256_file(elfs[opt]) for opt in opts},
        },
        "gate_g7": gate_g7,
        "gate_g7_ok": all_g7_ok,
        "calibration": cal_results,
        "calibration_ok": all_cal_ok,
        "runs": runs,
        "cmdq_vs_target_est": deltas,
    }
    out_path = out_dir / "cmdq_cost_profile.json"
    out_path.write_text(json.dumps(report, indent=2), encoding="utf-8")

    print(f"=== CMDQ Cost Profile (git={git_rev}) ===")
    for opt in opts:
        g7 = gate_g7[opt]
        cal = cal_results[opt]
        print(
            f"[{opt}] Gate G7: ok={g7['gate_g7_ok']} ilm_span={g7['ilm_span']} B "
            f"({g7['ilm_util_pct']}%) dlm={g7['dlm_static_bytes']} B "
            f"stack_hdrm={g7['stack_headroom_bytes']} B | "
            f"cal_zero_pert={cal['zero_perturbation']}"
        )

    print("\n--- High-Miss & Reference Breakdown (cycles/frame & Mbps) ---")
    hdr = (
        f"{'case':30s} {'opt':3s} | {'tgt n+s':>7s} {'cq n+s':>7s} {'dw n+s':>7s} "
        f"{'d_n+s*':>7s} | {'cq tot':>7s} {'dw tot':>7s} | {'cq Mbps':>7s} {'dw Mbps':>7s} | "
        f"{'sub/f':>5s} {'mmio/f':>6s}"
    )
    print(hdr)
    print("-" * len(hdr))
    for cid in wanted_cases:
        for opt in opts:
            row = runs[cid][opt]
            t = row.get("natacc_target")
            c = row.get("natacc_cmdq")
            dw = row.get("natacc_cmdq_dw")
            if not c:
                continue
            t_ns = f"{t['cyc_nat_sched_per_frame']:7.1f}" if t else "    n/a"
            d_ns = f"{(c['cyc_nat_sched_per_frame'] - t['cyc_nat_sched_per_frame']):+7.1f}" if t else "    n/a"
            dw_ns = f"{dw['cyc_nat_sched_per_frame']:7.1f}" if dw else "    n/a"
            dw_tot = f"{dw['cyc_total_per_frame']:7.1f}" if dw else "    n/a"
            dw_mbps = f"{dw['egress_total_mbps']:7.2f}" if dw else "    n/a"
            sub_f = c["cmdq_submitted"] / max(1, c["frames_total"])
            mmio_f = c["cmdq_mmio_reads_per_frame"] + c["cmdq_mmio_writes_per_frame"]
            print(
                f"{cid:30s} {opt:3s} | {t_ns} {c['cyc_nat_sched_per_frame']:7.1f} {dw_ns} "
                f"{d_ns} | {c['cyc_total_per_frame']:7.1f} {dw_tot} | "
                f"{c['egress_total_mbps']:7.2f} {dw_mbps} | {sub_f:5.2f} {mmio_f:6.2f}"
            )
    print("* d_n+s is subtracted estimate (natacc_cmdq - natacc_target).")
    print(f"\nSaved full JSON -> {out_path}")

    if not all_cal_ok or not all_g7_ok:
        print(f"FAIL: gate_g7_ok={all_g7_ok}, calibration_ok={all_cal_ok}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
