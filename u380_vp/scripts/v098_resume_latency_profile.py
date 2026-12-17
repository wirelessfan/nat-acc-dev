#!/usr/bin/env python3
"""V0.9.8 P2 Zero-Perturbation N22 Resume Latency Profiler & Calibration Harness.

Measures exact RSP_READY -> RSP_OBSERVED -> WAITER_READY -> RESUME_BEGIN ->
DMA2_SUBMIT -> WIRE_DONE latency segments using the default-OFF VP-bypass
observer (--resume-profile) on unmodified production ELFs.

Features:
  - --self-test:
      1. Zero-perturbation calibration (OFF vs ON byte-identical product JSON, O2 & Os)
      2. Known-delay calibration (cmdq_copy_delay_us = 0, 20, 40, 80 us + 200 MHz cycle check)
      3. Negative failure injection (forced buffer overflow --resume-profile-cap 4,
         corrupted negative intervals, missing pairs, unmatched RSP, unclosed waiter)
  - Full same-input measurement matrix across O2/Os, 3 profiles (natacc_target control,
    natacc_cmdq, natacc_cmdq_dw), 3 DMA2 modes, busy vs idle wakeup, dedup/unique 16-ctx,
    mid-flight invalidation/refetch, hotspot shift, and long-window sustain (500ms/100ms).
"""

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
VP_ROOT = SCRIPT_DIR.parent
REPO_ROOT = VP_ROOT.parent
sys.path.insert(0, str(SCRIPT_DIR))

import v098_stage3_eval as s3


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _is_finite_num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool) and (v == v) and abs(float(v)) < 1e300


def _recompute_dist(vals: List[float]) -> Dict[str, float]:
    if not vals:
        return {"n": 0, "min": 0.0, "p50": 0.0, "p95": 0.0, "p99": 0.0, "max": 0.0, "mean": 0.0}
    sv = sorted(vals)
    n = len(sv)
    def pct(q: float) -> float:
        pos = q * (n - 1)
        lo = int(pos)
        hi = min(n - 1, lo + 1)
        frac = pos - lo
        return sv[lo] * (1.0 - frac) + sv[hi] * frac
    return {
        "n": n,
        "min": sv[0],
        "p50": pct(0.50),
        "p95": pct(0.95),
        "p99": pct(0.99),
        "max": sv[-1],
        "mean": sum(sv) / n,
    }


def validate_resume_profile(rp: Dict[str, Any], expect_cmdq: bool = True) -> Tuple[bool, List[str]]:
    """Strict integrity validator for a --resume-profile JSON payload.
    Verifies schema, counters, timestamp completeness & monotonicity, segment arithmetic,
    dedup RSP_READY/RSP_OBSERVED invariance, clock-cycle mapping, and summary stats.
    """
    reasons: List[str] = []
    if not isinstance(rp, dict):
        return False, ["top-level payload is not a JSON object"]

    meta = rp.get("meta")
    integ = rp.get("integrity")
    summary = rp.get("summary")
    samples = rp.get("samples")
    if not isinstance(meta, dict) or not isinstance(integ, dict) or not isinstance(summary, dict) or not isinstance(samples, list):
        return False, ["missing or invalid top-level sections (meta/integrity/summary/samples)"]

    if meta.get("symbols_loaded") is not True:
        reasons.append("symbols_loaded!=True")
    if meta.get("fw_ilm_delta_bytes", -1) != 0 or meta.get("fw_dlm_delta_bytes", -1) != 0 or meta.get("fw_stack_delta_bytes", -1) != 0:
        reasons.append("non-zero firmware memory delta in VP-bypass mode")
    sim_mhz = meta.get("sim_mhz")
    if not _is_finite_num(sim_mhz) or float(sim_mhz) <= 0.0:
        reasons.append(f"invalid meta.sim_mhz={sim_mhz}")
        sim_mhz_f = 200.0
    else:
        sim_mhz_f = float(sim_mhz)

    if not isinstance(meta.get("sample_count"), int) or isinstance(meta.get("sample_count"), bool) or meta.get("sample_count") != len(samples):
        reasons.append(f"meta.sample_count={meta.get('sample_count')} != len(samples)={len(samples)}")

    for key in ("overflow_dropped", "negative_interval_count", "missing_pair_count",
                "unclosed_waiter_count", "unmatched_rsp_count"):
        val = integ.get(key)
        if not isinstance(val, int) or isinstance(val, bool) or val != 0:
            reasons.append(f"integrity.{key}={val}")
    if integ.get("integrity_ok") is not True:
        reasons.append("integrity_ok!=True")

    if not expect_cmdq and len(samples) != 0:
        reasons.append(f"unexpected {len(samples)} CMDQ samples on non-CMDQ profile")

    allowed_kinds = {
        "normal", "dedup", "refetch", "err", "stale_drop", "late_epoch",
        "sync_refetch", "sync_ul_lookup", "sync_other_lookup"
    }
    kind_counts: Dict[str, int] = {}
    obs_reason_counts: Dict[str, int] = {}
    res_reason_counts: Dict[str, int] = {}
    dedup_rsp_ref: Dict[Tuple[int, int, int], Tuple[float, float]] = {}

    r2o_vals: List[float] = []
    o2w_vals: List[float] = []
    w2r_vals: List[float] = []
    r2r_vals: List[float] = []

    for idx, s in enumerate(samples):
        if len(reasons) >= 15:
            break
        if not isinstance(s, dict):
            reasons.append(f"sample[{idx}] is not an object")
            continue
        kind = s.get("sample_kind", "")
        if kind not in allowed_kinds:
            reasons.append(f"sample[{idx}] unknown sample_kind={kind!r}")
            continue
        kind_counts[kind] = kind_counts.get(kind, 0) + 1

        if kind in ("normal", "dedup", "refetch"):
            # 1. Required raw timestamps must exist, be finite, and >= 0
            req_ts = (
                "t_publish_us", "t_accept_us", "t_eng_start_us", "t_eng_done_us",
                "t_rsp_ready_us", "t_rsp_observed_us", "t_waiter_ready_us",
                "t_resume_begin_us", "t_ctx_release_us",
            )
            ts_map: Dict[str, float] = {}
            bad_ts = False
            for tk in req_ts:
                tv = s.get(tk)
                if not _is_finite_num(tv) or float(tv) < 0.0:
                    reasons.append(f"sample[{idx}] missing/invalid {tk}={tv}")
                    bad_ts = True
                    break
                ts_map[tk] = float(tv)
            if bad_ts:
                continue

            # 2. Raw timestamp monotonicity + reject release-time backfill (t_resume_begin == t_ctx_release)
            chain = [
                ("t_publish_us", "t_accept_us"),
                ("t_accept_us", "t_eng_start_us"),
                ("t_eng_start_us", "t_eng_done_us"),
                ("t_eng_done_us", "t_rsp_ready_us"),
                ("t_rsp_ready_us", "t_rsp_observed_us"),
                ("t_rsp_observed_us", "t_waiter_ready_us"),
                ("t_waiter_ready_us", "t_resume_begin_us"),
            ]
            for a, b in chain:
                if ts_map[b] + 1e-6 < ts_map[a]:
                    reasons.append(f"sample[{idx}] timestamp order violation {a}={ts_map[a]} > {b}={ts_map[b]}")
                    break
            if ts_map["t_ctx_release_us"] <= ts_map["t_resume_begin_us"] + 1e-6:
                reasons.append(
                    f"sample[{idx}] t_ctx_release_us={ts_map['t_ctx_release_us']} <= t_resume_begin_us={ts_map['t_resume_begin_us']}"
                )

            # 3. Segment-vs-timestamp arithmetic consistency
            segs = {
                "seg_ready_to_observed_us": ts_map["t_rsp_observed_us"] - ts_map["t_rsp_ready_us"],
                "seg_observed_to_waiter_ready_us": ts_map["t_waiter_ready_us"] - ts_map["t_rsp_observed_us"],
                "seg_waiter_ready_to_resume_us": ts_map["t_resume_begin_us"] - ts_map["t_waiter_ready_us"],
                "seg_ready_to_resume_us": ts_map["t_resume_begin_us"] - ts_map["t_rsp_ready_us"],
            }
            for sk, exp in segs.items():
                sv = s.get(sk)
                if not _is_finite_num(sv) or float(sv) < -1e-6:
                    reasons.append(f"sample[{idx}] invalid {sk}={sv}")
                    break
                if abs(float(sv) - exp) > 2e-3:
                    reasons.append(f"sample[{idx}] {sk}={sv} disagrees with timestamps ({exp:.6f})")
                    break

            r2o_vals.append(float(s["seg_ready_to_observed_us"]))
            o2w_vals.append(float(s["seg_observed_to_waiter_ready_us"]))
            w2r_vals.append(float(s["seg_waiter_ready_to_resume_us"]))
            r2r_vals.append(float(s["seg_ready_to_resume_us"]))

            # 4. Dedup RSP_READY & RSP_OBSERVED invariance across shared (epoch, cookie, rsp_seq)
            key3 = (int(s.get("queue_epoch", -1)), int(s.get("cookie", -1)), int(s.get("rsp_seq", -1)))
            if key3 in dedup_rsp_ref:
                ref_r, ref_o = dedup_rsp_ref[key3]
                if abs(ts_map["t_rsp_ready_us"] - ref_r) > 1e-5:
                    reasons.append(f"sample[{idx}] dedup RSP_READY mismatch {ts_map['t_rsp_ready_us']} != {ref_r}")
                if abs(ts_map["t_rsp_observed_us"] - ref_o) > 1e-5:
                    reasons.append(f"sample[{idx}] dedup RSP_OBSERVED mismatch {ts_map['t_rsp_observed_us']} != {ref_o}")
            else:
                dedup_rsp_ref[key3] = (ts_map["t_rsp_ready_us"], ts_map["t_rsp_observed_us"])

            # 5. Clock-cycle mapping & ISS cycle monotonicity
            for tk, ck in (
                ("t_rsp_ready_us", "sim_cyc_at_ready"),
                ("t_rsp_observed_us", "sim_cyc_at_observed"),
                ("t_waiter_ready_us", "sim_cyc_at_waiter_ready"),
                ("t_resume_begin_us", "sim_cyc_at_resume_begin"),
            ):
                cv = s.get(ck)
                if not isinstance(cv, int) or isinstance(cv, bool):
                    reasons.append(f"sample[{idx}] invalid {ck}={cv}")
                    break
                if abs(cv - round(ts_map[tk] * sim_mhz_f)) > 2:
                    reasons.append(f"sample[{idx}] {ck}={cv} disagrees with {tk}*{sim_mhz_f}")
                    break
            ic_r = s.get("iss_cyc_at_ready", -1)
            ic_o = s.get("iss_cyc_at_observed", -1)
            ic_res = s.get("iss_cyc_at_resume_begin", -1)
            if not (isinstance(ic_r, int) and isinstance(ic_o, int) and isinstance(ic_res, int) and ic_r <= ic_o <= ic_res):
                reasons.append(f"sample[{idx}] non-monotonic iss_cyc ({ic_r}, {ic_o}, {ic_res})")

            or_k = str(s.get("wait_reason_obs", ""))
            rr_k = str(s.get("wait_reason_resume", ""))
            obs_reason_counts[or_k] = obs_reason_counts.get(or_k, 0) + 1
            res_reason_counts[rr_k] = res_reason_counts.get(rr_k, 0) + 1

    # 6. Cross-check summary histograms & distribution stats against samples
    if summary.get("kind_hist") != kind_counts:
        reasons.append(f"summary.kind_hist mismatch: {summary.get('kind_hist')} != {kind_counts}")
    if summary.get("obs_reason_hist") != obs_reason_counts:
        reasons.append("summary.obs_reason_hist mismatch")
    if summary.get("resume_reason_hist") != res_reason_counts:
        reasons.append("summary.resume_reason_hist mismatch")

    for sk, arr in (
        ("ready_to_observed_us", r2o_vals),
        ("observed_to_waiter_ready_us", o2w_vals),
        ("waiter_ready_to_resume_us", w2r_vals),
        ("ready_to_resume_us", r2r_vals),
    ):
        rep = summary.get(sk)
        exp = _recompute_dist(arr)
        if not isinstance(rep, dict) or rep.get("n") != exp["n"]:
            reasons.append(f"summary.{sk}.n mismatch")
            continue
        for mk in ("min", "p50", "p95", "p99", "max", "mean"):
            rv = rep.get(mk)
            if not _is_finite_num(rv) or abs(float(rv) - exp[mk]) > 2e-3:
                reasons.append(f"summary.{sk}.{mk}={rv} != {exp[mk]:.6f}")
                break

    return (len(reasons) == 0), reasons


def build_p2_extra_scenarios(
    scen_dir: Path,
    s3_specs: Dict[str, s3.CaseSpec],
) -> Dict[str, Dict[str, Any]]:
    """Build P2-specific fixed scenarios complementing Stage 3's 38 scenarios."""
    extras: Dict[str, Dict[str, Any]] = {}

    # 1. Idle single-miss WFI wakeup with 20us copy delay (pure idle CPU baseline)
    sc_idle = s3_specs["micro_q1_40us_boundary"].builder()
    sc_idle["name"] = "p2_idle_wfi_20us"
    p = scen_dir / "p2_idle_wfi_20us.json"
    p.write_text(json.dumps(sc_idle))
    extras["p2_idle_wfi_20us"] = {
        "path": p, "sc": sc_idle, "sim_us": 30000.0, "tick_us": 50.0, "irq_mode": "irq",
        "copy_delay_us": 20.0, "max_inflight": 4,
        "profiles": ["natacc_cmdq", "natacc_cmdq_dw"], "group": "idle_wakeup",
    }

    # 2. 16-context dedup burst (all parked contexts share 2 hot entries -> multi-waiter dedup)
    base_dedup = s3_specs["t4_256f_miss"].builder()
    flat_l3 = []
    for b in base_dedup.get("dl_batches", []):
        flat_l3.extend(b.get("l3_hex", []))
    if len(flat_l3) >= 2:
        batches = []
        fid = 100000
        for bi in range(4):
            l3s = [flat_l3[j % 2] for j in range(16)]
            batches.append({
                "batch_id": bi,
                "arrival_us": 100.0 + bi * 300.0,
                "first_frame_id": fid,
                "now_tick": bi + 1,
                "l3_hex": l3s,
            })
            fid += len(l3s)
        sc_dedup = dict(base_dedup)
        sc_dedup["name"] = "p2_16ctx_dedup_multiwaiter"
        sc_dedup["dl_batches"] = batches
        sc_dedup["ul_aggregates"] = []
        p2 = scen_dir / "p2_16ctx_dedup_multiwaiter.json"
        p2.write_text(json.dumps(sc_dedup))
        extras["p2_16ctx_dedup_multiwaiter"] = {
            "path": p2, "sc": sc_dedup, "sim_us": 30000.0, "tick_us": 50.0, "irq_mode": "irq",
            "copy_delay_us": 10.0, "max_inflight": 4,
            "profiles": ["natacc_cmdq", "natacc_cmdq_dw"], "group": "dedup_multiwaiter",
        }

    # 3. Hotspot shift (working-set phase shift: 32 old hotspot flows -> 32 new hotspot flows)
    if len(flat_l3) >= 64:
        shift_batches = []
        fid = 200000
        bi = 0
        for rnd in range(4):
            for grp in range(4):
                l3s = flat_l3[grp * 8 : (grp + 1) * 8]
                shift_batches.append({
                    "batch_id": bi,
                    "arrival_us": 100.0 + rnd * 500.0 + grp * 80.0,
                    "first_frame_id": fid,
                    "now_tick": bi + 1,
                    "l3_hex": l3s,
                })
                fid += len(l3s)
                bi += 1
        for rnd in range(4):
            for grp in range(4):
                l3s = flat_l3[32 + grp * 8 : 32 + (grp + 1) * 8]
                shift_batches.append({
                    "batch_id": bi,
                    "arrival_us": 2500.0 + rnd * 500.0 + grp * 80.0,
                    "first_frame_id": fid,
                    "now_tick": bi + 1,
                    "l3_hex": l3s,
                })
                fid += len(l3s)
                bi += 1
        sc_shift = dict(base_dedup)
        sc_shift["name"] = "p2_hotspot_shift"
        sc_shift["dl_batches"] = shift_batches
        sc_shift["ul_aggregates"] = []
        p3 = scen_dir / "p2_hotspot_shift.json"
        p3.write_text(json.dumps(sc_shift))
        extras["p2_hotspot_shift"] = {
            "path": p3, "sc": sc_shift, "sim_us": 40000.0, "tick_us": 50.0, "irq_mode": "irq",
            "copy_delay_us": 0.0, "max_inflight": 4,
            "profiles": ["natacc_target", "natacc_cmdq", "natacc_cmdq_dw"], "group": "cache_shift",
        }

    return extras


def run_vp_once(
    vp_bin: Path,
    elf: Path,
    profile: str,
    scen_path: Path,
    out_json: Path,
    sim_us: float,
    tick_us: float = 50.0,
    irq_mode: str = "irq",
    copy_delay_us: float = 0.0,
    max_inflight: int = 4,
    resume_out: Optional[Path] = None,
    resume_cap: Optional[int] = None,
) -> subprocess.CompletedProcess:
    if out_json.exists():
        out_json.unlink()
    if resume_out is not None and resume_out.exists():
        resume_out.unlink()

    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", profile,
        "--n22-mhz", "200",
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--sdio-replay", str(scen_path),
        "--sdio-out", str(out_json),
    ]
    if tick_us > 0.0:
        cmd += ["--tick-us", str(tick_us)]
    if profile in s3.CMDQ_PROFILES:
        cmd += [
            "--cmdq-copy-delay-us", f"{copy_delay_us:g}",
            "--cmdq-max-inflight", str(max_inflight),
        ]
    if resume_out is not None:
        cmd += ["--resume-profile", str(resume_out)]
    if resume_cap is not None:
        cmd += ["--resume-profile-cap", str(resume_cap)]
    return subprocess.run(cmd, cwd=out_json.parent, capture_output=True, text=True)


def run_self_test(
    vp_bin: Path,
    elf_o2: Path,
    elf_os: Path,
    out_dir: Path,
    s3_specs: Dict[str, s3.CaseSpec],
) -> int:
    print("[Self-Test] Running P2 resume-latency probe calibration & negative injection...")
    st_dir = out_dir / "self_test"
    st_dir.mkdir(parents=True, exist_ok=True)
    scen_t4 = st_dir / "t4_256f_miss.json"
    scen_t4.write_text(json.dumps(s3_specs["t4_256f_miss"].builder()))
    scen_q1 = st_dir / "q1_cal.json"
    scen_q1.write_text(json.dumps(s3_specs["micro_q1_40us_boundary"].builder()))

    # 1. Zero-perturbation calibration (OFF vs ON byte-identical product JSON on O2 & Os)
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        off_p = st_dir / f"cal_{opt}_off.json"
        on_p = st_dir / f"cal_{opt}_on.json"
        rp_p = st_dir / f"cal_{opt}_resume.json"
        r1 = run_vp_once(vp_bin, elf, "natacc_cmdq_dw", scen_t4, off_p, 30000.0)
        r2 = run_vp_once(vp_bin, elf, "natacc_cmdq_dw", scen_t4, on_p, 30000.0, resume_out=rp_p)
        if r1.returncode != 0 or r2.returncode != 0:
            print(f"[FAIL] Calibration VP run failed for {opt}: rc={r1.returncode}/{r2.returncode}")
            print(r1.stderr[-500:] if r1.stderr else "")
            print(r2.stderr[-500:] if r2.stderr else "")
            return 1
        if off_p.read_text() != on_p.read_text():
            print(f"[FAIL] Product JSON differs with --resume-profile ON vs OFF ({opt})!")
            return 1
        rp = json.loads(rp_p.read_text())
        ok, reasons = validate_resume_profile(rp, expect_cmdq=True)
        if not ok:
            print(f"[FAIL] Integrity check failed on {opt}: {reasons}")
            return 1
        print(f"  [PASS] Zero-perturbation calibration ({opt}): product JSON byte-identical, "
              f"samples={rp['meta']['sample_count']}, integrity_ok=True")

    # 2. Known-delay time mapping calibration (0, 20, 40, 80 us + 200 MHz clock check)
    measured_eng = []
    for d_us in (0.0, 20.0, 40.0, 80.0):
        out_p = st_dir / f"delay_{int(d_us)}.json"
        rp_p = st_dir / f"delay_{int(d_us)}_resume.json"
        r = run_vp_once(vp_bin, elf_o2, "natacc_cmdq_dw", scen_q1, out_p, 30000.0,
                        copy_delay_us=d_us, resume_out=rp_p)
        if r.returncode != 0:
            print(f"[FAIL] Known-delay run failed at {d_us} us")
            return 1
        rp = json.loads(rp_p.read_text())
        ok, reasons = validate_resume_profile(rp, expect_cmdq=True)
        if not ok or len(rp["samples"]) == 0:
            print(f"[FAIL] Known-delay integrity failed at {d_us} us: {reasons}")
            return 1
        s0 = rp["samples"][0]
        eng_us = s0["t_rsp_ready_us"] - s0["t_accept_us"]
        cyc_err = abs(s0["sim_cyc_at_ready"] - round(s0["t_rsp_ready_us"] * 200.0))
        if cyc_err > 1:
            print(f"[FAIL] 200 MHz cycle mapping error={cyc_err} at {d_us} us")
            return 1
        measured_eng.append((d_us, eng_us))
    base_eng = measured_eng[0][1]
    for d_us, eng_us in measured_eng[1:]:
        err = abs((eng_us - base_eng) - d_us)
        if err > 1.0:
            print(f"[FAIL] Known-delay delta mismatch for +{d_us} us: got +{eng_us - base_eng:.3f} us")
            return 1
    print("  [PASS] Known-delay & 200 MHz mapping calibration: " +
          ", ".join(f"{int(d)}us->{e:.2f}us" for d, e in measured_eng))

    # 3a. Negative test: forced buffer overflow (--resume-profile-cap 4) MUST fail validation
    ov_out = st_dir / "overflow_out.json"
    ov_rp = st_dir / "overflow_resume.json"
    r = run_vp_once(vp_bin, elf_o2, "natacc_cmdq_dw", scen_t4, ov_out, 30000.0,
                    resume_out=ov_rp, resume_cap=4)
    if r.returncode != 0:
        print("[FAIL] Overflow VP run unexpectedly crashed")
        return 1
    rp_ov = json.loads(ov_rp.read_text())
    ok_ov, _ = validate_resume_profile(rp_ov, expect_cmdq=True)
    if ok_ov or rp_ov["integrity"]["overflow_dropped"] <= 0:
        print(f"[FAIL] Forced overflow was NOT detected! ok={ok_ov}, dropped={rp_ov['integrity']['overflow_dropped']}")
        return 1
    print(f"  [PASS] Negative test (buffer overflow cap=4): rejected with dropped={rp_ov['integrity']['overflow_dropped']}")

    # 3b. Negative test: synthetic corrupted payloads (11 classes)
    base_good = json.loads((st_dir / "cal_O2_resume.json").read_text())
    def _corrupt_dedup_rsp(d):
        s0 = json.loads(json.dumps(d["samples"][0]))
        s0["sample_kind"] = "dedup"
        s0["is_dedup_waiter"] = True
        s0["t_rsp_ready_us"] = s0["t_rsp_ready_us"] + 0.25
        s0["seg_ready_to_observed_us"] = max(0.0, s0["t_rsp_observed_us"] - s0["t_rsp_ready_us"])
        s0["seg_ready_to_resume_us"] = max(0.0, s0["t_resume_begin_us"] - s0["t_rsp_ready_us"])
        d["samples"].append(s0)
        d["meta"]["sample_count"] = len(d["samples"])

    neg_cases = [
        ("negative_interval", lambda d: d["samples"][0].__setitem__("seg_ready_to_observed_us", -0.5)),
        ("missing_pair", lambda d: d["integrity"].__setitem__("missing_pair_count", 1)),
        ("unmatched_rsp", lambda d: d["integrity"].__setitem__("unmatched_rsp_count", 1)),
        ("unclosed_waiter", lambda d: d["integrity"].__setitem__("unclosed_waiter_count", 1)),
        ("missing_symbols", lambda d: d["meta"].__setitem__("symbols_loaded", False)),
        ("sample_count_mismatch", lambda d: d["meta"].__setitem__("sample_count", len(d["samples"]) + 1)),
        ("timestamp_order_inversion", lambda d: d["samples"][0].__setitem__("t_waiter_ready_us", d["samples"][0]["t_rsp_observed_us"] - 1.0)),
        ("segment_arithmetic_tamper", lambda d: d["samples"][0].__setitem__("seg_ready_to_resume_us", d["samples"][0]["seg_ready_to_resume_us"] + 5.0)),
        ("release_backfill_equal", lambda d: d["samples"][0].__setitem__("t_ctx_release_us", d["samples"][0]["t_resume_begin_us"])),
        ("sim_cyc_clock_tamper", lambda d: d["samples"][0].__setitem__("sim_cyc_at_ready", d["samples"][0]["sim_cyc_at_ready"] + 50)),
        ("summary_stats_tamper", lambda d: d["summary"]["ready_to_resume_us"].__setitem__("p50", d["summary"]["ready_to_resume_us"]["p50"] + 10.0)),
        ("dedup_rsp_ready_overwrite", _corrupt_dedup_rsp),
    ]
    for label, mutator in neg_cases:
        corrupted = json.loads(json.dumps(base_good))
        mutator(corrupted)
        ok_c, _ = validate_resume_profile(corrupted, expect_cmdq=True)
        if ok_c:
            print(f"[FAIL] Negative test ({label}) was NOT rejected!")
            return 1
    print(f"  [PASS] Negative tests ({len(neg_cases)} corrupted payload classes): all rejected")
    print("[Self-Test] ALL PASS")
    return 0


def resolve_elf(opt: str, explicit: Optional[Path], artifacts_dir: Optional[Path], build_dir: Path) -> Path:
    if explicit is not None:
        return explicit.resolve()
    if artifacts_dir is not None:
        cand = artifacts_dir.resolve() / f"sdio_{opt}.elf"
        if not cand.exists():
            raise FileNotFoundError(f"Precompiled ELF not found: {cand}")
        return cand
    built = s3.build_sdio_fw(build_dir, opt=opt)
    dst = build_dir / f"sdio_{opt}.elf"
    if built.resolve() != dst.resolve():
        shutil.copy2(built, dst)
    return dst


def main() -> int:
    ap = argparse.ArgumentParser(description="V0.9.8 P2 Resume Latency Measurement & Calibration")
    ap.add_argument("--out-dir", type=Path, default=VP_ROOT / "build" / "p2_resume_latency")
    ap.add_argument("--self-test", action="store_true", help="Run calibration & negative-injection self-tests")
    ap.add_argument("--vp-bin", type=Path, default=None)
    ap.add_argument("--artifacts", type=Path, default=None, help="Directory containing precompiled sdio_O2.elf / sdio_Os.elf")
    ap.add_argument("--elf-o2", type=Path, default=None)
    ap.add_argument("--elf-os", type=Path, default=None)
    args = ap.parse_args()

    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    runs_dir = out_dir / "runs"
    runs_dir.mkdir(parents=True, exist_ok=True)

    vp_bin = args.vp_bin.resolve() if args.vp_bin else s3.build_vp_bin(with_vpp=True)
    elf_dir = out_dir / "artifacts"
    elf_dir.mkdir(parents=True, exist_ok=True)
    elf_o2 = resolve_elf("O2", args.elf_o2, args.artifacts, elf_dir)
    elf_os = resolve_elf("Os", args.elf_os, args.artifacts, elf_dir)

    s3_specs = {spec.case_id: spec for spec in s3.build_case_registry()}

    if args.self_test:
        return run_self_test(vp_bin, elf_o2, elf_os, out_dir, s3_specs)

    st_rc = run_self_test(vp_bin, elf_o2, elf_os, out_dir, s3_specs)
    if st_rc != 0:
        return st_rc

    g7 = {}
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        info = s3.audit_elf_gate_g7(elf)
        info["ilm_text_free_bytes"] = int(info["ilm_limit"]) - int(info["ilm_bytes"])
        info["ilm_free_bytes"] = int(info["ilm_limit"]) - int(info["ilm_span"])
        g7[opt] = info

    scen_dir = out_dir / "scenarios"
    scen_dir.mkdir(parents=True, exist_ok=True)
    extra_specs = build_p2_extra_scenarios(scen_dir, s3_specs)

    # Core P2 measurement matrix covering all required fixed inputs in Spec 20
    selected_s3 = [
        "micro_tick0_first_tail",
        "micro_q1_40us_boundary",
        "micro_q1_80us_full_wire",
        "cache_cold_start",
        "cache_warm_steady",
        "t2_mixed_4u32f",
        "t4_297b_125us",
        "t4_256f_miss",
        "cache_scale_512f",
        "dma2_sync_parity",
        "dma2_async_parity",
        "dma2_hw_sg_parity",
        "micro_ctrl_inv_same_flow_order",
        "res_inflight_1",
        "res_inflight_16",
        "neg_dma2_err_isolation",
        "sustain_t2_500ms",
        "sustain_t4_256f_100ms",
    ]

    runs: List[Dict[str, Any]] = []
    all_ok = True
    scen_hashes: Dict[str, str] = {}

    def execute_case(
        case_id: str,
        group: str,
        sc_obj: Dict[str, Any],
        scen_path: Path,
        sim_us: float,
        tick_us: float,
        irq_mode: str,
        copy_delay_us: float,
        max_inflight: int,
        profiles: List[str],
    ):
        nonlocal all_ok
        scen_hashes[case_id] = sha256_file(scen_path)
        oracle = s3.build_scenario_oracle(sc_obj)
        for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
            for prof in profiles:
                tag = f"{case_id}_{opt}_{prof}"
                res_p = runs_dir / f"{tag}_result.json"
                rp_p = runs_dir / f"{tag}_resume.json"
                t0 = time.monotonic()
                cp = run_vp_once(
                    vp_bin, elf, prof, scen_path, res_p, sim_us,
                    tick_us=tick_us, irq_mode=irq_mode,
                    copy_delay_us=copy_delay_us, max_inflight=max_inflight,
                    resume_out=rp_p,
                )
                wall_s = time.monotonic() - t0
                if cp.returncode != 0 or not res_p.exists() or not rp_p.exists():
                    print(f"[FAIL] {tag}: rc={cp.returncode}")
                    all_ok = False
                    continue
                res = json.loads(res_p.read_text())
                rp = json.loads(rp_p.read_text())
                expect_cmdq = (prof in s3.CMDQ_PROFILES)
                ok, reasons = validate_resume_profile(rp, expect_cmdq=expect_cmdq)
                if not ok:
                    print(f"[FAIL] {tag} integrity: {reasons}")
                    all_ok = False
                quartiles = s3.compute_quartile_dl_p99(res, oracle)
                sm = rp["summary"]
                r2r = sm["ready_to_resume_us"]
                r2o = sm["ready_to_observed_us"]
                o2w = sm["observed_to_waiter_ready_us"]
                w2r = sm["waiter_ready_to_resume_us"]
                row = {
                    "case_id": case_id,
                    "group": group,
                    "opt": opt,
                    "profile": prof,
                    "copy_delay_us": copy_delay_us,
                    "max_inflight": max_inflight,
                    "wall_s": round(wall_s, 3),
                    "integrity_ok": ok,
                    "fail_reasons": reasons,
                    "egress_total_mbps": res.get("egress_total_mbps", 0.0),
                    "cpu_headroom_pct": res.get("cpu_headroom_pct", 0.0),
                    "dl_e2e_p99_us": res.get("dl_e2e_p99_us", 0.0),
                    "dl_e2e_p99_quartiles_us": quartiles,
                    "sample_count": rp["meta"]["sample_count"],
                    "integrity": rp["integrity"],
                    "kind_hist": sm["kind_hist"],
                    "obs_reason_hist": sm["obs_reason_hist"],
                    "resume_reason_hist": sm["resume_reason_hist"],
                    "ready_to_observed_us": r2o,
                    "ready_to_observed_busy_us": sm["ready_to_observed_busy_us"],
                    "ready_to_observed_idle_us": sm["ready_to_observed_idle_us"],
                    "observed_to_waiter_ready_us": o2w,
                    "waiter_ready_to_resume_us": w2r,
                    "ready_to_resume_us": r2r,
                    "ready_to_resume_busy_us": sm["ready_to_resume_busy_us"],
                    "ready_to_resume_idle_us": sm["ready_to_resume_idle_us"],
                    "resume_to_dma2_submit_us": sm["resume_to_dma2_submit_us"],
                    "resume_to_wire_done_us": sm["resume_to_wire_done_us"],
                }
                runs.append(row)
                print(f"[{'PASS' if ok else 'FAIL'}] {case_id:30s} -{opt} {prof:14s} "
                      f"n={r2r['n']:4d} r2o_p50={r2o['p50']:6.2f} o2w_p50={o2w['p50']:5.2f} "
                      f"w2r_p50={w2r['p50']:6.2f} r2r_p50={r2r['p50']:6.2f} r2r_p99={r2r['p99']:6.2f} "
                      f"max={r2r['max']:6.2f}us ({wall_s:.2f}s)")

    for cid in selected_s3:
        sp = s3_specs[cid]
        sc_obj = sp.builder()
        sc_path = scen_dir / f"{cid}.json"
        sc_path.write_text(json.dumps(sc_obj))
        execute_case(
            cid, sp.group, sc_obj, sc_path, sp.sim_us, sp.tick_us, sp.irq_mode,
            sp.cmdq_copy_delay_us, sp.cmdq_max_inflight, list(sp.profiles),
        )

    for cid, esp in extra_specs.items():
        execute_case(
            cid, esp["group"], esp["sc"], esp["path"], esp["sim_us"], esp["tick_us"], esp["irq_mode"],
            esp["copy_delay_us"], esp["max_inflight"], esp["profiles"],
        )

    git_rev = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"], cwd=REPO_ROOT, text=True).strip()
    summary = {
        "meta": {
            "git_rev": git_rev,
            "compiler": s3.get_compiler_info(),
            "fw_src_sha256": sha256_file(VP_ROOT / "firmware" / "n22_sdio_fw.c"),
            "vp_bin_sha256": sha256_file(vp_bin),
            "elf_o2_sha256": sha256_file(elf_o2),
            "elf_os_sha256": sha256_file(elf_os),
            "scenario_sha256": scen_hashes,
            "gate_g7": g7,
            "all_passed": all_ok,
            "total_runs": len(runs),
        },
        "runs": runs,
    }
    sum_path = out_dir / "p2_resume_latency_summary.json"
    sum_path.write_text(json.dumps(summary, indent=2) + "\n")
    print(f"\n[P2 Resume Latency] runs={len(runs)} all_passed={all_ok} -> {sum_path}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
