#!/usr/bin/env python3
"""V0.9.8 Stage 3: Unified, replayable 3-way evaluation harness.

Compares the exact same SDIO product ELF and exact same deterministic scenario JSON
across three hardware profiles:
  - natacc_target   (baseline legacy DMA1 + legacy DMA2)
  - natacc_cmdq     (CMD/RSP async DMA1 + legacy DMA2)
  - natacc_cmdq_dw  (CMD/RSP async DMA1 + native 4-ch DW AXI DMAC)

Every run persists:
  - scenario JSON + SHA256
  - git HEAD, compiler version, VP binary SHA256, ELF SHA256, Gate G7 audit
  - exact CLI command, exit code, wall time, raw VP JSON
  - machine-readable summary.json, summary.csv, and human-readable report.md
"""

from __future__ import annotations

import argparse
import csv
import dataclasses
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = ROOT.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tools"))

from build_vp import build as build_vp_bin, rv32_compiler  # noqa: E402
from n22_sdio_cmdq_verify import (  # noqa: E402
    _assert_q1_exact_timing,
    _base_scenario,
    _decode_all_dl_l3,
    _expected_dl_l3,
    _make_dl_tcp,
)
from n22_sdio_replay import (  # noqa: E402
    DP_PORT_USB_RNDIS,
    DP_PORT_WIFI_SDIO,
    _make_flow_setup,
    build_sdio_fw,
    generate_traffic_scenario,
    make_static_rules,
)
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402
from rndis_models import decode_rndis_rx_aggregate  # noqa: E402
from sdio_models import decode_sdio_tx_adma_aggregate  # noqa: E402

DP_PORT_DTD = 0
ALL_PROFILES = ("natacc_target", "natacc_cmdq", "natacc_cmdq_dw")
ALL_OPTS = ("O2", "Os")


@dataclasses.dataclass
class CaseSpec:
    case_id: str
    group: str
    description: str
    builder: Callable[[], dict[str, Any]]
    profiles: tuple[str, ...] = ALL_PROFILES
    irq_mode: str = "irq"
    tick_us: float = 50.0
    sim_us: float = 60000.0
    cmdq_copy_delay_us: float = 0.0
    cmdq_max_inflight: int = 4
    seed: int = 20260983
    expected_rc: int = 0
    is_negative: bool = False
    check_3way_fwd_parity: bool = True
    check_exact_byte_parity: bool = False
    thresholds: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)
    custom_validator: Callable[[dict[str, Any], str, str, dict[str, Any]], list[dict[str, Any]]] | None = None


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def get_git_info() -> dict[str, Any]:
    def _run(args: list[str]) -> str:
        try:
            cp = subprocess.run(args, cwd=REPO_ROOT, capture_output=True, text=True, check=True)
            return cp.stdout.strip()
        except Exception:
            return "unknown"

    head = _run(["git", "rev-parse", "HEAD"])
    branch = _run(["git", "rev-parse", "--abbrev-ref", "HEAD"])
    dirty = bool(_run(["git", "status", "--porcelain"]))
    return {"head": head, "branch": branch, "dirty": dirty}


def get_compiler_info() -> dict[str, str]:
    try:
        gcc = str(rv32_compiler())
        cp = subprocess.run([gcc, "--version"], capture_output=True, text=True, check=True)
        first_line = cp.stdout.splitlines()[0].strip() if cp.stdout else "unknown"
        return {"path": gcc, "version": first_line}
    except Exception as exc:
        return {"path": "unknown", "version": f"error: {exc}"}


def compute_offered_stats(sc: dict[str, Any]) -> dict[str, Any]:
    """Compute exact offered UL/DL frame counts, L3 bytes, and offered window rate."""
    ul_frames = 0
    ul_bytes = 0
    dl_frames = 0
    dl_bytes = 0
    times_us: list[float] = []

    for agg in sc.get("ul_aggregates", []):
        times_us.append(float(agg.get("arrival_us", 0.0)))
        if "l3_hex" in agg:
            for hx in agg["l3_hex"]:
                ul_frames += 1
                ul_bytes += len(hx) // 2
        elif "raw_hex" in agg:
            raw = bytes.fromhex(agg["raw_hex"])
            port = agg.get("ingress_port", DP_PORT_WIFI_SDIO)
            if port == DP_PORT_WIFI_SDIO:
                dec = decode_sdio_tx_adma_aggregate(raw) if False else None
                _ = dec
            ul_frames += int(agg.get("frame_count", 0))
            ul_bytes += int(agg.get("l3_bytes", len(raw)))

    for b in sc.get("dl_batches", []):
        times_us.append(float(b.get("arrival_us", 0.0)))
        for hx in b.get("l3_hex", []):
            dl_frames += 1
            dl_bytes += len(hx) // 2

    t_min = min(times_us) if times_us else 0.0
    t_max = max(times_us) if times_us else 0.0
    offer_span_us = max(1.0, t_max - t_min)
    total_bytes = ul_bytes + dl_bytes
    return {
        "offered_ul_frames": ul_frames,
        "offered_dl_frames": dl_frames,
        "offered_total_frames": ul_frames + dl_frames,
        "offered_ul_l3_bytes": ul_bytes,
        "offered_dl_l3_bytes": dl_bytes,
        "offered_span_us": offer_span_us,
        "offered_total_mbps": (total_bytes * 8.0) / offer_span_us if total_bytes > 0 and t_max > t_min else 0.0,
    }


def _build_t2_mixed_4u32f() -> dict[str, Any]:
    """T2 baseline: 4 clients (2 USB + 2 SDIO), 32 flows, D40L 100MHz 4-bit, HW_SG, 12 ms."""
    sc = generate_traffic_scenario(
        "T2",
        [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO],
        agg_window_us=50.0,
        n_flows=32,
        duration_ms=12.0,
        sdio_chip_profile=1,
        seed=20260983,
    )
    sc["dma2_mode"] = 2  # HW_SG default performance mode
    sc["static_rules"] = make_static_rules(16)
    return sc


def build_case_registry() -> list[CaseSpec]:
    return [
        CaseSpec(
            case_id="t2_mixed_4u32f",
            group="core_t2",
            description="T2 4-client (2 USB + 2 SDIO) 32-flow mixed baseline, D40L 50MB/s, HW_SG, 12ms",
            builder=_build_t2_mixed_4u32f,
            irq_mode="irq",
            tick_us=50.0,
            sim_us=60000.0,
            cmdq_copy_delay_us=0.0,
            cmdq_max_inflight=4,
            seed=20260983,
            thresholds={
                "O2": {"min_egress_total_mbps": 150.0},
                "Os": {"min_egress_total_mbps": 150.0},
            },
        ),
    ]


def run_single_vp(
    vp_bin: Path,
    elf_path: Path,
    sc_path: Path,
    out_json: Path,
    *,
    profile: str,
    irq_mode: str,
    tick_us: float,
    sim_us: float,
    cmdq_copy_delay_us: float,
    cmdq_max_inflight: int,
    trace_path: Path | None = None,
) -> tuple[list[str], int, float, str, str, dict[str, Any] | None]:
    cmd = [
        str(vp_bin),
        "--elf", str(elf_path),
        "--profile", profile,
        "--n22-mhz", "200",
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--sdio-replay", str(sc_path),
        "--sdio-out", str(out_json),
    ]
    if tick_us > 0.0:
        cmd += ["--tick-us", str(tick_us)]
    if profile in ("natacc_cmdq", "natacc_cmdq_dw"):
        cmd += [
            "--cmdq-copy-delay-us", str(cmdq_copy_delay_us),
            "--cmdq-max-inflight", str(cmdq_max_inflight),
        ]
    if trace_path is not None:
        cmd += ["--trace-out", str(trace_path)]

    t0 = time.perf_counter()
    cp = subprocess.run(cmd, capture_output=True, text=True)
    wall_s = time.perf_counter() - t0
    res = json.loads(out_json.read_text(encoding="utf-8")) if out_json.exists() else None
    return cmd, cp.returncode, wall_s, cp.stdout, cp.stderr, res


def evaluate_run_gates(
    spec: CaseSpec,
    profile: str,
    opt: str,
    rc: int,
    res: dict[str, Any] | None,
    sc: dict[str, Any],
) -> list[dict[str, Any]]:
    gates: list[dict[str, Any]] = []

    def _add(name: str, threshold: str, measured: Any, passed: bool, reason: str = "") -> None:
        gates.append({
            "gate": name,
            "case_id": spec.case_id,
            "profile": profile,
            "opt": opt,
            "threshold": threshold,
            "measured": measured,
            "passed": bool(passed),
            "reason": "" if passed else (reason or f"{name} failed: measured={measured}, expected={threshold}"),
        })

    _add("exit_code", f"== {spec.expected_rc}", rc, rc == spec.expected_rc)
    if res is None:
        _add("json_present", "True", False, False, "VP did not emit output JSON")
        return gates

    fw = res.get("fw_counters", {})
    cmdq_hw = res.get("cmdq_hw") or {}
    dw_hw = res.get("dw_hw") or {}

    if not spec.is_negative:
        _add("abi_ok", "True", res.get("abi_ok"), bool(res.get("abi_ok")))
        _add("sim_done", "True", res.get("sim_done"), bool(res.get("sim_done")))
        _add("lifecycle_ok", "True", res.get("lifecycle_ok"), bool(res.get("lifecycle_ok")))
        _add(
            "zero_hw_fw_errs",
            "all == 0",
            {
                "owner_err": res.get("owner_err"),
                "buf_overflow_err": res.get("buf_overflow_err"),
                "tx_slot_err": res.get("tx_slot_err"),
                "hostid_err": res.get("hostid_err"),
                "punt_err": res.get("punt_err"),
                "unclosed_tx_reqs": res.get("unclosed_tx_reqs"),
                "sdio_credit_underflows": res.get("sdio_credit_underflows"),
                "fw_cmdq_errs": fw.get("fw_cmdq_errs", 0),
                "fw_dw_errs": fw.get("fw_dw_errs", 0),
                "dw_hw_err_cnt": dw_hw.get("err_cnt", 0),
            },
            (
                not res.get("owner_err")
                and not res.get("buf_overflow_err")
                and not res.get("tx_slot_err")
                and not res.get("hostid_err")
                and not res.get("punt_err")
                and res.get("unclosed_tx_reqs", 0) == 0
                and res.get("sdio_credit_underflows", 0) == 0
                and fw.get("fw_cmdq_errs", 0) == 0
                and fw.get("fw_dw_errs", 0) == 0
                and dw_hw.get("err_cnt", 0) == 0
            ),
        )
        exp_cmdq = 1 if profile in ("natacc_cmdq", "natacc_cmdq_dw") else 0
        exp_dw = 1 if profile == "natacc_cmdq_dw" else 0
        _add(
            "backend_enable",
            f"cmdq={exp_cmdq},dw={exp_dw}",
            f"cmdq={fw.get('fw_cmdq_enabled')},dw={fw.get('fw_dw_enabled')}",
            fw.get("fw_cmdq_enabled") == exp_cmdq and fw.get("fw_dw_enabled") == exp_dw,
        )
        if exp_cmdq:
            _add("cmdq_inflight_zero", "== 0", fw.get("fw_cmdq_inflight"), fw.get("fw_cmdq_inflight") == 0)

    # Configured threshold gates
    th = spec.thresholds.get(opt, {})
    th_prof = spec.thresholds.get(f"{profile}:{opt}", {})
    merged_th = {**th, **th_prof}
    if "min_egress_total_mbps" in merged_th:
        min_v = float(merged_th["min_egress_total_mbps"])
        got_v = float(res.get("egress_total_mbps", 0.0))
        _add("egress_total_mbps", f">= {min_v:.2f}", round(got_v, 3), got_v >= min_v)
    if "max_dl_usb_e2e_p99_us" in merged_th:
        max_v = float(merged_th["max_dl_usb_e2e_p99_us"])
        got_v = float(res.get("dl_usb_e2e_p99_us", 0.0))
        _add("dl_usb_e2e_p99_us", f"< {max_v:.2f}", round(got_v, 3), got_v < max_v)

    if spec.custom_validator is not None:
        gates.extend(spec.custom_validator(res, profile, opt, sc))

    _ = cmdq_hw
    return gates


def extract_row(
    spec: CaseSpec,
    profile: str,
    opt: str,
    sc_sha: str,
    elf_sha: str,
    cmd: list[str],
    rc: int,
    wall_s: float,
    res: dict[str, Any] | None,
    offered: dict[str, Any],
    gates: list[dict[str, Any]],
) -> dict[str, Any]:
    fw = (res or {}).get("fw_counters") or {}
    cmdq_hw = (res or {}).get("cmdq_hw") or {}
    dw_hw = (res or {}).get("dw_hw") or {}
    ph = (res or {}).get("phase_cycles_per_frame") or {}
    failed_gates = [g for g in gates if not g["passed"]]

    egress_span_us = float((res or {}).get("egress_span_us", 0.0))
    cpu_busy_us = float((res or {}).get("cpu_busy_us", 0.0))
    dma_hw_busy_us = float((res or {}).get("dma_hw_busy_us", 0.0))
    # Approximate overlap indicator: if CPU + DMA active time exceeds egress span, they overlapped
    overlap_ratio_pct = (
        max(0.0, (cpu_busy_us + dma_hw_busy_us - egress_span_us) / max(1e-6, dma_hw_busy_us) * 100.0)
        if dma_hw_busy_us > 0.0 and egress_span_us > 0.0
        else 0.0
    )

    return {
        "case_id": spec.case_id,
        "group": spec.group,
        "profile": profile,
        "opt": opt,
        "dma2_mode": (res or {}).get("dma2_mode", -1),
        "cmdq_max_inflight": spec.cmdq_max_inflight,
        "cmdq_copy_delay_us": spec.cmdq_copy_delay_us,
        "rc": rc,
        "expected_rc": spec.expected_rc,
        "passed": len(failed_gates) == 0,
        "fail_reasons": "; ".join(g["reason"] for g in failed_gates),
        "wall_s": round(wall_s, 3),
        "scenario_sha256": sc_sha,
        "elf_sha256": elf_sha,
        "cmd": " ".join(cmd),
        "offered_total_frames": offered["offered_total_frames"],
        "offered_total_mbps": round(offered["offered_total_mbps"], 3),
        "ul_fwd_frames": (res or {}).get("ul_fwd_frames", 0),
        "dl_fwd_frames": (res or {}).get("dl_fwd_frames", 0),
        "egress_total_mbps": round(float((res or {}).get("egress_total_mbps", 0.0)), 3),
        "egress_ul_mbps": round(float((res or {}).get("egress_ul_mbps", 0.0)), 3),
        "egress_dl_mbps": round(float((res or {}).get("egress_dl_mbps", 0.0)), 3),
        "egress_span_us": round(egress_span_us, 3),
        "cfm_drain_span_us": round(float((res or {}).get("cfm_drain_span_us", 0.0)), 3),
        "cpu_util_pct": round(float((res or {}).get("cpu_util_pct", 0.0)), 2),
        "cpu_headroom_pct": round(float((res or {}).get("cpu_headroom_pct", 0.0)), 2),
        "dma_busy_pct": round(float((res or {}).get("dma_busy_pct", 0.0)), 2),
        "hyperram_busy_pct": round(float((res or {}).get("hyperram_busy_pct", 0.0)), 2),
        "usb_busy_pct": round(float((res or {}).get("usb_busy_pct", 0.0)), 2),
        "sdio_busy_pct": round(float((res or {}).get("sdio_busy_pct", 0.0)), 2),
        "cpu_dma_overlap_pct": round(min(100.0, overlap_ratio_pct), 2),
        "ul_e2e_p99_us": round(float((res or {}).get("ul_e2e_p99_us", 0.0)), 3),
        "dl_e2e_p99_us": round(float((res or {}).get("dl_e2e_p99_us", 0.0)), 3),
        "dl_usb_e2e_p99_us": round(float((res or {}).get("dl_usb_e2e_p99_us", 0.0)), 3),
        "dl_sdio_e2e_p99_us": round(float((res or {}).get("dl_sdio_e2e_p99_us", 0.0)), 3),
        "dl_sdio_e2e_p999_us": round(float((res or {}).get("dl_sdio_e2e_p999_us", 0.0)), 3),
        "cyc_unwrap": round(float(ph.get("unwrap", 0.0)), 1),
        "cyc_nat": round(float(ph.get("nat", 0.0)), 1),
        "cyc_encap": round(float(ph.get("encap", 0.0)), 1),
        "cyc_dma": round(float(ph.get("dma", 0.0)), 1),
        "cyc_sched": round(float(ph.get("sched", 0.0)), 1),
        "cyc_isr": round(float(ph.get("isr", 0.0)), 1),
        "cyc_total": round(float(ph.get("total", 0.0)), 1),
        "cmdq_submitted": fw.get("fw_cmdq_submitted", 0),
        "cmdq_reaped": fw.get("fw_cmdq_reaped", 0),
        "cmdq_dedup_hits": fw.get("fw_cmdq_dedup_hits", 0),
        "cmdq_bypass_hits": fw.get("fw_cmdq_bypass_hits", 0),
        "cmdq_peak_ctx": fw.get("fw_cmdq_peak_ctx", 0),
        "cmdq_rsp_credit_stalls": cmdq_hw.get("rsp_credit_stalls", 0),
        "cmdq_inflight_stalls": cmdq_hw.get("inflight_stalls", 0),
        "dw_xfers_done": dw_hw.get("xfers_done", 0),
        "dw_lli_fetched": dw_hw.get("lli_fetched", 0),
        "sdio_credit_wait_us": round(float((res or {}).get("sdio_credit_wait_us", 0.0)), 3),
        "fw_sdio_credit_wait_us": round(float((res or {}).get("fw_sdio_credit_wait_us", 0.0)), 3),
        "dl_slot_wait_us": round(float((res or {}).get("dl_slot_wait_us", 0.0)), 3),
        "ul_owner_wait_us": round(float((res or {}).get("ul_owner_wait_us", 0.0)), 3),
        "fw_tx_slot_stalls": fw.get("fw_tx_slot_stalls", 0),
        "fw_sdio_credit_stalls": fw.get("fw_sdio_credit_stalls", 0),
        "fw_punt_enqueued": fw.get("fw_punt_enqueued", 0),
        "fw_punt_ring_drops": fw.get("fw_punt_ring_drops", 0),
        "stack_used_bytes": fw.get("fw_sched_stack_used_bytes", 0),
        "stack_free_bytes": fw.get("fw_sched_stack_free_bytes", 0),
        "fw_wfi_count": fw.get("fw_wfi_count", 0),
        "fw_ext_irq_count": fw.get("fw_ext_irq_count", 0),
        "fw_timer_irq_count": fw.get("fw_timer_irq_count", 0),
    }


def write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows:
        return
    fieldnames = list(rows[0].keys())
    with path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            w.writerow(r)


def render_markdown_report(summary: dict[str, Any]) -> str:
    meta = summary["metadata"]
    rows = summary["rows"]
    gates = summary["gates"]
    g7 = summary["gate_g7"]

    lines: list[str] = [
        "# V0.9.8 Stage 3 Evaluation Report",
        "",
        f"- **Git HEAD**: `{meta['git']['head']}` (`{meta['git']['branch']}`, dirty={meta['git']['dirty']})",
        f"- **Host**: `{meta['host']['platform']}` ({meta['host']['machine']})",
        f"- **Compiler**: `{meta['compiler']['version']}`",
        f"- **VP Binary SHA256**: `{meta['vp_bin_sha256'][:16]}...`",
        f"- **Trace Enabled**: `{meta['trace_enabled']}`"
        + (" (NOTE: Perfetto trace enabled; adds host serialization overhead)" if meta["trace_enabled"] else ""),
        "",
        "## Gate G7 ELF Budget Audit (64 KiB ILM / 64 KiB DLM)",
        "",
        "| Opt | ELF SHA256 (16B) | ILM Used (B) | ILM Free (B) | DLM Static (B) | Stack Headroom (B) | Gate G7 |",
        "| --- | --- | ---: | ---: | ---: | ---: | --- |",
    ]
    for opt, info in g7.items():
        lines.append(
            f"| `-{opt}` | `{info['elf_sha256'][:16]}` | {info['ilm_bytes']} | "
            f"{info['ilm_free_bytes']} | {info['dlm_static_bytes']} | "
            f"{info['stack_headroom_bytes']} | {'PASS' if info['gate_g7_ok'] else 'FAIL'} |"
        )

    lines += [
        "",
        "## 3-Way Same-Traffic Summary",
        "",
        "| Case | Group | Opt | Profile | Egress Mbps | Headroom % | Cyc/Frm (NAT/DMA/Sched) | DL P99 µs | USB P99 µs | SDIO P99 µs | CfmDrain µs | Status |",
        "| --- | --- | --- | --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | --- |",
    ]
    for r in rows:
        cyc_str = f"{r['cyc_total']:.0f} ({r['cyc_nat']:.0f}/{r['cyc_dma']:.0f}/{r['cyc_sched']:.0f})"
        status = "PASS" if r["passed"] else f"FAIL ({r['fail_reasons']})"
        lines.append(
            f"| `{r['case_id']}` | {r['group']} | `-{r['opt']}` | `{r['profile']}` | "
            f"{r['egress_total_mbps']:.2f} | {r['cpu_headroom_pct']:.1f} | {cyc_str} | "
            f"{r['dl_e2e_p99_us']:.1f} | {r['dl_usb_e2e_p99_us']:.1f} | {r['dl_sdio_e2e_p99_us']:.1f} | "
            f"{r['cfm_drain_span_us']:.1f} | {status} |"
        )

    failed = [g for g in gates if not g["passed"]]
    lines += [
        "",
        f"## Gate Results ({len(gates) - len(failed)}/{len(gates)} PASS)",
        "",
    ]
    if not failed:
        lines.append("All configured correctness, parity, and performance gates PASSED.")
    else:
        lines += [
            "| Case | Opt | Profile | Gate | Threshold | Measured | Reason |",
            "| --- | --- | --- | --- | --- | --- | --- |",
        ]
        for g in failed:
            lines.append(
                f"| `{g['case_id']}` | `-{g['opt']}` | `{g['profile']}` | `{g['gate']}` | "
                f"{g['threshold']} | {g['measured']} | {g['reason']} |"
            )

    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=ROOT / "build" / "v098_stage3_eval",
        help="Output directory for scenarios, raw runs, summary.json, summary.csv, report.md",
    )
    parser.add_argument("--vp-bin", type=Path, default=None, help="Existing VP binary path (default: build via CMake)")
    parser.add_argument(
        "--artifacts",
        type=Path,
        default=None,
        help="Optional directory with precompiled sdio_O2.elf / sdio_Os.elf",
    )
    parser.add_argument("--opts", default="O2,Os", help="Comma-separated opt levels (default: O2,Os)")
    parser.add_argument(
        "--profiles",
        default=",".join(ALL_PROFILES),
        help="Comma-separated profiles (default: natacc_target,natacc_cmdq,natacc_cmdq_dw)",
    )
    parser.add_argument("--groups", default="", help="Comma-separated case groups to run (default: all)")
    parser.add_argument("--cases", default="", help="Comma-separated specific case IDs to run")
    parser.add_argument("--trace", action="store_true", help="Enable Perfetto trace output (adds host overhead)")
    parser.add_argument("--list", action="store_true", help="List available cases and exit")
    args = parser.parse_args()

    registry = build_case_registry()
    if args.list:
        for spec in registry:
            print(f"{spec.group:16s} {spec.case_id:28s} {spec.description}")
        return 0

    opts = [x.strip() for x in args.opts.split(",") if x.strip()]
    profiles = [x.strip() for x in args.profiles.split(",") if x.strip()]
    want_groups = {x.strip() for x in args.groups.split(",") if x.strip()}
    want_cases = {x.strip() for x in args.cases.split(",") if x.strip()}

    selected = [
        s for s in registry
        if (not want_groups or s.group in want_groups)
        and (not want_cases or s.case_id in want_cases)
    ]
    if not selected:
        print("No matching cases selected.", file=sys.stderr)
        return 2

    out_dir = args.out_dir.resolve()
    sc_dir = out_dir / "scenarios"
    runs_dir = out_dir / "runs"
    art_dir = out_dir / "artifacts"
    for d in (out_dir, sc_dir, runs_dir, art_dir):
        d.mkdir(parents=True, exist_ok=True)

    vp_bin = args.vp_bin.resolve() if args.vp_bin else build_vp_bin(with_vpp=True)
    if not vp_bin.exists():
        raise FileNotFoundError(f"VP binary not found: {vp_bin}")

    elfs: dict[str, Path] = {}
    elf_hashes: dict[str, str] = {}
    g7_audit: dict[str, dict[str, Any]] = {}
    all_gates: list[dict[str, Any]] = []

    for opt in opts:
        if args.artifacts:
            cand = args.artifacts.resolve() / f"sdio_{opt}.elf"
            if not cand.exists():
                raise FileNotFoundError(f"Precompiled ELF not found: {cand}")
            elf_path = cand
        else:
            built = build_sdio_fw(art_dir, opt=opt)
            elf_path = art_dir / f"sdio_{opt}.elf"
            if built != elf_path:
                shutil.copy2(built, elf_path)
        elfs[opt] = elf_path
        elf_hashes[opt] = sha256_file(elf_path)
        g7 = audit_elf_gate_g7(elf_path)
        g7["elf_sha256"] = elf_hashes[opt]
        g7["ilm_free_bytes"] = 65536 - int(g7["ilm_bytes"])
        g7_audit[opt] = g7
        all_gates.append({
            "gate": "gate_g7_elf_budget",
            "case_id": "_global",
            "profile": "_all",
            "opt": opt,
            "threshold": "ILM<=65536B, DLM<=65536B, bounds_ok",
            "measured": f"ILM={g7['ilm_bytes']}B (free={g7['ilm_free_bytes']}B), stack_hdrm={g7['stack_headroom_bytes']}B",
            "passed": bool(g7["gate_g7_ok"]),
            "reason": "" if g7["gate_g7_ok"] else f"Gate G7 failed for -{opt}: {g7}",
        })

    rows: list[dict[str, Any]] = []

    for spec in selected:
        sc = spec.builder()
        sc_bytes = (json.dumps(sc, indent=2, sort_keys=True) + "\n").encode("utf-8")
        sc_sha = sha256_bytes(sc_bytes)
        sc_path = sc_dir / f"{spec.case_id}.json"
        sc_path.write_bytes(sc_bytes)
        offered = compute_offered_stats(sc)

        run_profiles = [p for p in profiles if p in spec.profiles]
        for opt in opts:
            per_opt_res: dict[str, dict[str, Any] | None] = {}
            for profile in run_profiles:
                out_json = runs_dir / f"{spec.case_id}__{profile}__{opt}.json"
                trace_path = (runs_dir / f"{spec.case_id}__{profile}__{opt}_trace.json") if args.trace else None
                cmd, rc, wall_s, _stdout, _stderr, res = run_single_vp(
                    vp_bin,
                    elfs[opt],
                    sc_path,
                    out_json,
                    profile=profile,
                    irq_mode=spec.irq_mode,
                    tick_us=spec.tick_us,
                    sim_us=spec.sim_us,
                    cmdq_copy_delay_us=spec.cmdq_copy_delay_us,
                    cmdq_max_inflight=spec.cmdq_max_inflight,
                    trace_path=trace_path,
                )
                per_opt_res[profile] = res
                gates = evaluate_run_gates(spec, profile, opt, rc, res, sc)
                all_gates.extend(gates)
                row = extract_row(
                    spec, profile, opt, sc_sha, elf_hashes[opt], cmd, rc, wall_s, res, offered, gates
                )
                rows.append(row)
                tag = "PASS" if row["passed"] else "FAIL"
                print(
                    f"[{tag}] {spec.case_id:24s} -{opt} {profile:15s} "
                    f"egress={row['egress_total_mbps']:6.2f} Mbps hr={row['cpu_headroom_pct']:5.1f}% "
                    f"dl_p99={row['dl_e2e_p99_us']:6.1f}us cyc={row['cyc_total']:6.1f} ({wall_s:.2f}s)",
                    flush=True,
                )

            # 3-way same-scenario forward count & optional exact-byte parity
            if spec.check_3way_fwd_parity and len(run_profiles) >= 2 and all(per_opt_res[p] is not None for p in run_profiles):
                base_p = run_profiles[0]
                base_r = per_opt_res[base_p]
                assert base_r is not None
                base_sig = (base_r["ul_fwd_frames"], base_r["dl_fwd_frames"])
                for p in run_profiles[1:]:
                    cur_r = per_opt_res[p]
                    assert cur_r is not None
                    cur_sig = (cur_r["ul_fwd_frames"], cur_r["dl_fwd_frames"])
                    ok_par = cur_sig == base_sig
                    all_gates.append({
                        "gate": "3way_fwd_parity",
                        "case_id": spec.case_id,
                        "profile": f"{base_p} vs {p}",
                        "opt": opt,
                        "threshold": f"ul/dl fwd == {base_sig}",
                        "measured": str(cur_sig),
                        "passed": ok_par,
                        "reason": "" if ok_par else f"Forward count mismatch: {base_p}={base_sig} vs {p}={cur_sig}",
                    })
                if spec.check_exact_byte_parity:
                    base_l3 = Counter(_decode_all_dl_l3(base_r))
                    for p in run_profiles[1:]:
                        cur_r = per_opt_res[p]
                        assert cur_r is not None
                        cur_l3 = Counter(_decode_all_dl_l3(cur_r))
                        ok_b = cur_l3 == base_l3
                        all_gates.append({
                            "gate": "3way_exact_dl_byte_parity",
                            "case_id": spec.case_id,
                            "profile": f"{base_p} vs {p}",
                            "opt": opt,
                            "threshold": "exact decoded DL L3 Counter match",
                            "measured": f"frames={sum(cur_l3.values())}",
                            "passed": ok_b,
                            "reason": "" if ok_b else f"Decoded DL L3 mismatch between {base_p} and {p}",
                        })

    summary = {
        "metadata": {
            "git": get_git_info(),
            "host": {
                "platform": platform.platform(),
                "machine": platform.machine(),
                "python": platform.python_version(),
            },
            "compiler": get_compiler_info(),
            "vp_bin": str(vp_bin),
            "vp_bin_sha256": sha256_file(vp_bin),
            "trace_enabled": bool(args.trace),
            "opts": opts,
            "profiles": profiles,
            "cases": [s.case_id for s in selected],
        },
        "gate_g7": g7_audit,
        "rows": rows,
        "gates": all_gates,
        "all_passed": all(g["passed"] for g in all_gates),
    }

    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    write_csv(out_dir / "summary.csv", rows)
    (out_dir / "report.md").write_text(render_markdown_report(summary), encoding="utf-8")

    n_fail = sum(not g["passed"] for g in all_gates)
    print(f"\n[Stage 3 Eval] gates={len(all_gates) - n_fail}/{len(all_gates)} PASS -> {out_dir}")
    return 0 if n_fail == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
