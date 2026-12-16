#!/usr/bin/env python3
"""V0.9.8 P0 Task 1: Zero-perturbation DW AXI DMAC HW_SG cost breakdown profiler.

Runs the exact same unmodified SDIO ELF and frozen Stage 3 scenario JSON across
natacc_target / natacc_cmdq / natacc_cmdq_dw and -O2 / -Os using the VP's
OFF-by-default `--dw-profile` instrumentation hook, calibrates probe-ON vs
probe-OFF delta (expecting 0.0 cycle perturbation), and attributes cycles to:
  - Pure active compute vs busy-wait polling (spin MMIO + spin loop)
  - Exact DW MMIO reads/writes per register (aggregated across ch0..ch3)
  - Executed `fence w,o` and `fence i,r` instructions
  - DLM reads/writes during SDI1_PHASE_DMA
  - Function-level cycle & instruction breakdown via ELF symbol table (`nm -S`)
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = ROOT.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tools"))

from build_vp import build as build_vp_bin, rv32_compiler  # noqa: E402
from n22_sdio_replay import build_sdio_fw  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402
from v098_stage3_eval import (  # noqa: E402
    ALL_OPTS,
    ALL_PROFILES,
    build_case_registry,
    get_compiler_info,
    sha256_file,
)

DEFAULT_CASES = (
    "t1_delay_ack",
    "t2_mixed_4u32f",
    "t4_297b_125us",
    "t4_256f_miss",
    "cache_scale_512f",
    "sustain_t4_256f_100ms",
    "dma2_hw_sg_parity",
    "dma2_async_parity",
    "dma2_sync_parity",
)

DW_COMMON_REGS = {
    0x000: "IDREG",
    0x010: "CFGREG",
    0x018: "CHEN_L",
    0x01C: "CHEN_H",
    0x030: "COMMON_INTSTATUS",
    0x058: "RESETREG",
}

DW_CH_REGS = {
    0x00: "CH_SAR_L",
    0x04: "CH_SAR_H",
    0x08: "CH_DAR_L",
    0x0C: "CH_DAR_H",
    0x10: "CH_BLOCK_TS",
    0x18: "CH_CTL_L",
    0x1C: "CH_CTL_H",
    0x20: "CH_CFG_L",
    0x24: "CH_CFG_H",
    0x28: "CH_LLP_L",
    0x2C: "CH_LLP_H",
    0x30: "CH_STATUS_L",
    0x80: "CH_INTSTATUS_ENA",
    0x88: "CH_INTSTATUS",
    0x90: "CH_INTSIGNAL_ENA",
    0x98: "CH_INTCLEAR",
}

LEGACY_DMA2_REGS = {
    0x00: "LEG_CTRL",
    0x04: "LEG_STATUS",
    0x08: "LEG_SRC",
    0x0C: "LEG_DST",
    0x10: "LEG_LEN",
    0x14: "LEG_SG_PTR",
    0x18: "LEG_SG_CNT",
    0x1C: "LEG_SEQ_SUB",
    0x20: "LEG_SEQ_DONE",
    0x24: "LEG_ERR_STAT",
}


def classify_dma2_reg(off: int, is_dw: bool) -> str:
    if not is_dw:
        return LEGACY_DMA2_REGS.get(off, f"LEG_0x{off:03x}")
    if off < 0x100:
        return DW_COMMON_REGS.get(off, f"DW_COM_0x{off:03x}")
    ch_off = (off - 0x100) % 0x100
    return DW_CH_REGS.get(ch_off, f"DW_CH_0x{ch_off:02x}")


def find_nm_tool() -> str:
    cc = rv32_compiler()
    if cc:
        prefix = str(cc).rsplit("gcc", 1)[0]
        cand = prefix + "nm"
        if shutil.which(cand) or Path(cand).exists():
            return cand
    for cand in ("riscv64-unknown-elf-nm", "riscv32-unknown-elf-nm", "nm"):
        if shutil.which(cand):
            return cand
    raise RuntimeError("No RISC-V nm tool found")


def load_elf_symbols(elf_path: Path) -> list[tuple[int, int, str]]:
    """Return sorted list of (start_pc, end_pc, name) for text symbols."""
    nm = find_nm_tool()
    out = subprocess.check_output(
        [nm, "-S", "--numeric-sort", str(elf_path)],
        text=True,
        stderr=subprocess.DEVNULL,
    )
    syms: list[tuple[int, int, str]] = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            addr_s, size_s, stype, name = parts
            if stype in ("T", "t", "W", "w"):
                start = int(addr_s, 16)
                size = int(size_s, 16)
                if size > 0:
                    syms.append((start, start + size, name))
    syms.sort()
    return syms


def map_pc_to_funcs(
    pc_profile: list[list[Any]], syms: list[tuple[int, int, str]]
) -> dict[str, dict[str, float]]:
    import bisect

    starts = [s[0] for s in syms]
    agg: dict[str, dict[str, float]] = defaultdict(
        lambda: {"insns": 0.0, "cyc": 0.0, "dma_insns": 0.0, "dma_cyc": 0.0}
    )
    for pc, cnt, cyc, dcnt, dcyc in pc_profile:
        idx = bisect.bisect_right(starts, pc) - 1
        name = "<unknown>"
        if idx >= 0 and syms[idx][0] <= pc < syms[idx][1]:
            name = syms[idx][2]
        entry = agg[name]
        entry["insns"] += float(cnt)
        entry["cyc"] += float(cyc)
        entry["dma_insns"] += float(dcnt)
        entry["dma_cyc"] += float(dcyc)
    return dict(agg)


def run_vp_profile(
    vp_bin: Path,
    elf_path: Path,
    sc_path: Path,
    out_json: Path,
    prof_json: Path | None,
    profile: str,
    sim_us: float,
    irq_mode: str,
    tick_us: float,
    cmdq_max_inflight: int,
    cmdq_copy_delay_us: float,
) -> dict[str, Any]:
    cmd = [
        str(vp_bin),
        "--elf", str(elf_path),
        "--profile", profile,
        "--sdio-replay", str(sc_path),
        "--sdio-out", str(out_json),
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--tick-us", str(tick_us),
        "--cmdq-max-inflight", str(cmdq_max_inflight),
        "--cmdq-copy-delay-us", str(cmdq_copy_delay_us),
        "--trace-out", str(out_json.with_suffix(".trace.json")),
    ]
    if prof_json is not None:
        cmd.extend(["--dw-profile", str(prof_json)])
    p = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if p.returncode != 0:
        raise RuntimeError(
            f"VP failed rc={p.returncode} profile={profile} cmd={' '.join(cmd)}\n"
            f"stdout={p.stdout}\nstderr={p.stderr}"
        )
    res = json.loads(out_json.read_text())
    # Clean trace file to keep disk light
    tr = out_json.with_suffix(".trace.json")
    if tr.exists():
        tr.unlink()
    return res


def summarize_profile(
    res: dict[str, Any],
    prof: dict[str, Any],
    syms: list[tuple[int, int, str]],
    profile: str,
) -> dict[str, Any]:
    is_dw = (profile == "natacc_cmdq_dw")
    frames = max(1, int(prof["frames_total"]))
    fc = res.get("fw_counters", {})
    dw_hw = res.get("dw_hw") or {}

    reg_agg: dict[str, dict[str, float]] = defaultdict(
        lambda: {"reads": 0.0, "writes": 0.0, "read_cyc": 0.0, "write_cyc": 0.0}
    )
    for off_hex, st in prof["dma2_mmio"]["by_reg"].items():
        off = int(off_hex, 16)
        rname = classify_dma2_reg(off, is_dw)
        e = reg_agg[rname]
        e["reads"] += st["reads"]
        e["writes"] += st["writes"]
        e["read_cyc"] += st["read_cyc"]
        e["write_cyc"] += st["write_cyc"]

    func_map = map_pc_to_funcs(prof["pc_profile"], syms)
    top_dma_funcs = sorted(
        ((k, v) for k, v in func_map.items() if v["dma_cyc"] > 0.0 or "dma2" in k or "dw_" in k),
        key=lambda kv: kv[1]["dma_cyc"],
        reverse=True,
    )[:25]

    dma_phase_cyc = float(prof["dma_phase_cyc"])
    cpu_busy_cyc = float(prof["cpu_busy_cyc"])
    poll_spin_cyc = float(prof["poll_wait"]["spin_total_cyc"])
    poll_first_cyc = float(prof["poll_wait"]["first_check_cyc"])
    pure_active_dma_cyc = max(0.0, dma_phase_cyc - poll_spin_cyc)

    return {
        "frames": frames,
        "egress_mbps": float(res.get("egress_total_mbps", 0.0)),
        "cyc_total_per_frame": cpu_busy_cyc / frames,
        "cyc_dma_per_frame": dma_phase_cyc / frames,
        "poll_spin_cyc_per_frame": poll_spin_cyc / frames,
        "poll_spin_mmio_cyc_per_frame": float(prof["poll_wait"]["spin_mmio_cyc"]) / frames,
        "poll_spin_loop_cyc_per_frame": float(prof["poll_wait"]["spin_loop_cyc"]) / frames,
        "poll_spin_iters_per_frame": float(prof["poll_wait"]["spin_iters"]) / frames,
        "poll_first_check_cnt_per_frame": float(prof["poll_wait"]["first_checks"]) / frames,
        "poll_first_check_cyc_per_frame": poll_first_cyc / frames,
        "dma_non_spin_est_cyc_per_frame": pure_active_dma_cyc / frames,
        "dma_non_spin_est_note": "Heuristic residual: dma_phase_cyc - detected_same_pc_400ns_poll_spin (includes first-check, MMIO, fence, and unclassified cycles)",
        "pure_active_dma_cyc_per_frame": pure_active_dma_cyc / frames,
        "mmio_reads_per_frame": float(prof["dma2_mmio"]["reads"]) / frames,
        "mmio_writes_per_frame": float(prof["dma2_mmio"]["writes"]) / frames,
        "mmio_read_cyc_per_frame": float(prof["dma2_mmio"]["read_cyc"]) / frames,
        "mmio_write_cyc_per_frame": float(prof["dma2_mmio"]["write_cyc"]) / frames,
        "mmio_total_cyc_per_frame": (
            float(prof["dma2_mmio"]["read_cyc"]) + float(prof["dma2_mmio"]["write_cyc"])
        ) / frames,
        "fence_wo_per_frame": float(prof["fence"]["wo_cnt"]) / frames,
        "fence_ir_per_frame": float(prof["fence"]["ir_cnt"]) / frames,
        "fence_dma_wo_per_frame": float(prof["fence"]["dma_wo_cnt"]) / frames,
        "fence_dma_ir_per_frame": float(prof["fence"]["dma_ir_cnt"]) / frames,
        "fence_dma_cyc_per_frame": (
            float(prof["fence"]["dma_wo_cyc"]) + float(prof["fence"]["dma_ir_cyc"])
        ) / frames,
        "dlm_writes_dma_per_frame": float(prof["dlm"]["writes_dma"]) / frames,
        "dlm_reads_dma_per_frame": float(prof["dlm"]["reads_dma"]) / frames,
        "dlm_write_cyc_dma_per_frame": float(prof["dlm"]["write_cyc_dma"]) / frames,
        "fw_dw_kicks": int(fc.get("fw_dw_kicks", 0)),
        "fw_dw_single_xfers": int(fc.get("fw_dw_single_xfers", 0)),
        "fw_dw_lli_chains": int(fc.get("fw_dw_lli_chains", 0)),
        "fw_dw_lli_descs": int(fc.get("fw_dw_lli_descs", 0)),
        "fw_dma2_kicks": int(fc.get("fw_dma2_kicks", 0)),
        "fw_dma2_sg_chains": int(fc.get("fw_dma2_sg_chains", 0)),
        "fw_dma2_sg_descs": int(fc.get("fw_dma2_sg_descs", 0)),
        "dw_hw_xfers": int(dw_hw.get("xfers_done", 0)),
        "dw_hw_llis": int(dw_hw.get("lli_fetched", 0)),
        "mmio_by_reg": {
            k: {
                "reads": int(v["reads"]),
                "writes": int(v["writes"]),
                "reads_pf": v["reads"] / frames,
                "writes_pf": v["writes"] / frames,
                "read_cyc_pf": v["read_cyc"] / frames,
                "write_cyc_pf": v["write_cyc"] / frames,
            }
            for k, v in sorted(reg_agg.items(), key=lambda kv: kv[1]["read_cyc"] + kv[1]["write_cyc"], reverse=True)
        },
        "top_dma_funcs": [
            {
                "func": name,
                "cyc_pf": v["cyc"] / frames,
                "insns_pf": v["insns"] / frames,
                "dma_cyc_pf": v["dma_cyc"] / frames,
                "dma_insns_pf": v["dma_insns"] / frames,
            }
            for name, v in top_dma_funcs
        ],
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="V0.9.8 P0 DW HW_SG cost breakdown profiler")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "build/dw_cost_profile")
    ap.add_argument("--cases", type=str, default=",".join(DEFAULT_CASES))
    ap.add_argument("--opts", type=str, default="O2,Os")
    ap.add_argument("--profiles", type=str, default=",".join(ALL_PROFILES))
    args = ap.parse_args()

    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    case_ids = [c.strip() for c in args.cases.split(",") if c.strip()]
    opts = [o.strip() for o in args.opts.split(",") if o.strip()]
    profiles = [p.strip() for p in args.profiles.split(",") if p.strip()]

    vp_bin = build_vp_bin(with_vpp=True)
    compiler_info = get_compiler_info()

    registry = {c.case_id: c for c in build_case_registry()}
    for cid in case_ids:
        if cid not in registry:
            raise ValueError(f"Unknown case_id: {cid}")

    elfs: dict[str, Path] = {}
    elf_meta: dict[str, dict[str, Any]] = {}
    elf_syms: dict[str, list[tuple[int, int, str]]] = {}

    for opt in opts:
        elf_dir = out_dir / f"elf_{opt}"; elf_dir.mkdir(parents=True, exist_ok=True); elf_path = build_sdio_fw(elf_dir, opt=opt)
        elfs[opt] = elf_path
        elf_syms[opt] = load_elf_symbols(elf_path)
        g7 = audit_elf_gate_g7(elf_path)
        elf_meta[opt] = {
            "elf_sha256": sha256_file(elf_path),
            "gate_g7": g7,
        }

    # 1. Probe-ON vs Probe-OFF calibration on t4_256f_miss (natacc_cmdq_dw)
    calibration: dict[str, Any] = {}
    cal_case = registry["t4_256f_miss"]
    cal_sc_path = out_dir / "sc_cal_t4_256f_miss.json"
    cal_sc_path.write_text(json.dumps(cal_case.builder(), indent=2))
    for opt in opts:
        res_off = run_vp_profile(
            vp_bin, elfs[opt], cal_sc_path,
            out_dir / f"cal_{opt}_off.json", None,
            "natacc_cmdq_dw", cal_case.sim_us, cal_case.irq_mode,
            cal_case.tick_us, cal_case.cmdq_max_inflight, cal_case.cmdq_copy_delay_us,
        )
        res_on = run_vp_profile(
            vp_bin, elfs[opt], cal_sc_path,
            out_dir / f"cal_{opt}_on.json", out_dir / f"cal_{opt}_prof.json",
            "natacc_cmdq_dw", cal_case.sim_us, cal_case.irq_mode,
            cal_case.tick_us, cal_case.cmdq_max_inflight, cal_case.cmdq_copy_delay_us,
        )
        d_busy = float(res_on["cpu_busy_us"]) - float(res_off["cpu_busy_us"])
        d_dma = float(res_on["phase_cycles_per_frame"]["dma"]) - float(res_off["phase_cycles_per_frame"]["dma"])
        d_mbps = float(res_on["egress_total_mbps"]) - float(res_off["egress_total_mbps"])
        full_eq = (res_on == res_off)
        calibration[opt] = {
            "cpu_busy_us_off": res_off["cpu_busy_us"],
            "cpu_busy_us_on": res_on["cpu_busy_us"],
            "delta_cpu_busy_us": d_busy,
            "delta_dma_us": d_dma,
            "delta_egress_mbps": d_mbps,
            "full_json_identical": full_eq,
            "zero_perturbation": (full_eq and abs(d_busy) == 0.0 and abs(d_dma) == 0.0 and abs(d_mbps) == 0.0),
        }
        print(
            f"[Calibration -{opt}] cpu_busy_delta={d_busy:.6f}us dma_delta={d_dma:.6f}us "
            f"mbps_delta={d_mbps:.6f} full_json_identical={full_eq} "
            f"zero_perturbation={calibration[opt]['zero_perturbation']}"
        )

    # 2. Full breakdown runs
    results: dict[str, dict[str, dict[str, Any]]] = {}
    for cid in case_ids:
        spec = registry[cid]
        sc_path = out_dir / f"sc_{cid}.json"
        sc_path.write_text(json.dumps(spec.builder(), indent=2))
        results[cid] = {}
        for opt in opts:
            results[cid][opt] = {}
            for prof_name in profiles:
                out_json = out_dir / f"res_{cid}_{opt}_{prof_name}.json"
                prof_json = out_dir / f"prof_{cid}_{opt}_{prof_name}.json"
                res = run_vp_profile(
                    vp_bin, elfs[opt], sc_path, out_json, prof_json,
                    prof_name, spec.sim_us, spec.irq_mode, spec.tick_us,
                    spec.cmdq_max_inflight, spec.cmdq_copy_delay_us,
                )
                prof_data = json.loads(prof_json.read_text())
                summary = summarize_profile(res, prof_data, elf_syms[opt], prof_name)
                results[cid][opt][prof_name] = summary
                # Remove large raw prof json after summarizing
                prof_json.unlink(missing_ok=True)
            # Print compact A/B line for cmdq vs cmdq_dw
            if "natacc_cmdq" in results[cid][opt] and "natacc_cmdq_dw" in results[cid][opt]:
                c = results[cid][opt]["natacc_cmdq"]
                d = results[cid][opt]["natacc_cmdq_dw"]
                print(
                    f"[{cid:22s} -{opt}] "
                    f"dma: {c['cyc_dma_per_frame']:6.1f} -> {d['cyc_dma_per_frame']:6.1f} "
                    f"(+{d['cyc_dma_per_frame']-c['cyc_dma_per_frame']:5.1f}) | "
                    f"tot: {c['cyc_total_per_frame']:6.1f} -> {d['cyc_total_per_frame']:6.1f} | "
                    f"DW active={d['pure_active_dma_cyc_per_frame']:5.1f} "
                    f"poll_spin={d['poll_spin_cyc_per_frame']:5.1f} "
                    f"mmio={d['mmio_total_cyc_per_frame']:5.1f} "
                    f"(R={d['mmio_reads_per_frame']:4.1f},W={d['mmio_writes_per_frame']:4.1f}) "
                    f"fence={d['fence_dma_wo_per_frame']+d['fence_dma_ir_per_frame']:4.1f} "
                    f"mbps={c['egress_mbps']:5.1f}->{d['egress_mbps']:5.1f}"
                )

    report = {
        "compiler": compiler_info,
        "elf_meta": elf_meta,
        "calibration": calibration,
        "results": results,
    }
    out_summary = out_dir / "dw_cost_profile.json"
    out_summary.write_text(json.dumps(report, indent=2) + "\n")
    print(f"\nSaved DW cost breakdown JSON to {out_summary}")
    hard_errs = []
    for opt in opts:
        if not elf_meta[opt]["gate_g7"].get("gate_g7_ok", False):
            hard_errs.append(f"Gate G7 FAILED for -{opt}")
        if not calibration[opt].get("zero_perturbation", False):
            hard_errs.append(f"Probe zero-perturbation / full-JSON check FAILED for -{opt}")
    if hard_errs:
        for e in hard_errs:
            print(f"ERROR: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
