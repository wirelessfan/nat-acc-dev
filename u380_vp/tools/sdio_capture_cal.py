#!/usr/bin/env python3
"""V0.9.6 Batch 2: Real-Board SDIO CMD53 Capture Auditor, Profile Calibrator & Gate G7 ELF Budget Checker.

Cross-platform pure-Python tool (Windows & Linux, zero external binary dependencies):
  1. Audit real-board or synthetic CMD53 RX/TX raw binary captures against AIC 8800DW / 8800D40L ADMA rules.
  2. Calibrate a `--sdio-profile-json` file from measured CMD53 timing samples and validate it strictly.
  3. Audit RV32EMAC ELF32 binaries against U380 Gate G7 (64 KiB ILM + 24 KiB DLM static/stack headroom).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import statistics
import struct
import sys
import tempfile
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
U380_ROOT = TOOLS_DIR.parent
SCRIPTS_DIR = U380_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from sdio_models import (  # noqa: E402
    SDIO_BLOCK_SIZE,
    build_golden_sdio_vectors,
    decode_sdio_rx_aggregate,
    decode_sdio_tx_adma_aggregate,
)

# U380 Gate G7 Memory Map Constants (matches u380_mem_map.hpp & n22_ul_fw.ld)
ILM_BASE = 0x00000000
ILM_SIZE = 64 * 1024  # 64 KiB
DLM_BASE = 0x10000000
DLM_FIXED_END = 0x10007000  # SW cache + ctrl(0x1800) + scratch(0x5800..0x6740) + SG banks(0x6800..0x7000)
DLM_DATA_BASE = 0x1000A000
DLM_DATA_SIZE = 24 * 1024  # 24 KiB (.data + .bss + stack)
DLM_MIN_STACK_HEADROOM = 4096  # >= 4 KiB stack headroom required for N22 SDIO FW


def audit_cmd53_rx_capture(raw: bytes) -> dict[str, Any]:
    """Audit a raw CMD53 RX 512B-aligned aggregate capture."""
    if not raw:
        raise ValueError("Empty RX capture")
    block_aligned = (len(raw) % SDIO_BLOCK_SIZE) == 0
    parsed = decode_sdio_rx_aggregate(raw)
    msg_counts: dict[str, int] = {}
    for m in parsed.messages:
        k = f"0x{m.msg_type:02x}"
        msg_counts[k] = msg_counts.get(k, 0) + 1
    return {
        "direction": "rx",
        "bus_bytes": len(raw),
        "blocks": (len(raw) + SDIO_BLOCK_SIZE - 1) // SDIO_BLOCK_SIZE,
        "block_aligned": block_aligned,
        "sha256": hashlib.sha256(raw).hexdigest(),
        "data_frames": len(parsed.frames),
        "total_l3_bytes": sum(len(f.l3_bytes) for f in parsed.frames),
        "messages": msg_counts,
        "error_offset": parsed.error_offset,
        "error_reason": parsed.error_reason,
        "ok": block_aligned and parsed.error_offset is None,
    }


def audit_cmd53_tx_capture(raw: bytes, chip_profile: str = "aic_d40l_adma") -> dict[str, Any]:
    """Audit a raw CMD53 TX 512B-aligned ADMA aggregate capture (DW or D40L CRC-8)."""
    if not raw:
        raise ValueError("Empty TX capture")
    block_aligned = (len(raw) % SDIO_BLOCK_SIZE) == 0
    parsed = decode_sdio_tx_adma_aggregate(raw, profile=chip_profile)
    valid_bytes = 0
    if parsed.frames:
        last_f = parsed.frames[-1]
        valid_bytes = last_f.offset + 4 + ((4 + 28 + len(last_f.l3_bytes) + 3) & ~3)
    tail_pad = raw[valid_bytes:]
    tail_pad_zero = all(b == 0 for b in tail_pad)
    return {
        "direction": "tx",
        "chip_profile": chip_profile,
        "bus_bytes": len(raw),
        "blocks": (len(raw) + SDIO_BLOCK_SIZE - 1) // SDIO_BLOCK_SIZE,
        "block_aligned": block_aligned,
        "valid_bytes": valid_bytes,
        "tail_pad_bytes": len(tail_pad),
        "tail_pad_zero": tail_pad_zero,
        "sha256": hashlib.sha256(raw).hexdigest(),
        "frame_count": len(parsed.frames),
        "total_l3_bytes": sum(len(f.l3_bytes) for f in parsed.frames),
        "hostids": [f.hostid for f in parsed.frames],
        "error_offset": parsed.error_offset,
        "error_reason": parsed.error_reason,
        "ok": block_aligned and parsed.error_offset is None and tail_pad_zero and len(parsed.frames) > 0,
    }


def calibrate_profile_from_samples(samples_obj: dict[str, Any]) -> dict[str, Any]:
    """Derive a validated `--sdio-profile-json` dict from measured real-board CMD53 timing samples."""
    rate = float(samples_obj.get("sdio_rate_mb_s", 50.0))
    if not math.isfinite(rate) or rate <= 0.0:
        raise ValueError(f"Invalid sdio_rate_mb_s: {rate}")

    cmd53_us = float(samples_obj.get("sdio_cmd53_us", 5.0))
    block_gap_us = float(samples_obj.get("sdio_block_gap_us", 0.3))
    txns = samples_obj.get("cmd53_txns", [])
    if txns:
        residuals: list[tuple[int, float]] = []
        for t in txns:
            blks = int(t["blocks"])
            dur = float(t["dur_us"])
            if blks < 1 or not math.isfinite(dur) or dur <= 0.0:
                raise ValueError(f"Invalid cmd53_txn entry: {t}")
            wire_us = (blks * SDIO_BLOCK_SIZE) / rate
            overhead = max(0.0, dur - wire_us)
            residuals.append((blks, overhead))
        xs = [float(b - 1) for b, _ in residuals]
        ys = [ov for _, ov in residuals]
        if len(residuals) >= 2 and (max(xs) > min(xs)):
            mx = sum(xs) / len(xs)
            my = sum(ys) / len(ys)
            denom = sum((x - mx) ** 2 for x in xs)
            slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / denom
            intercept = my - slope * mx
            block_gap_us = round(max(0.0, slope), 3)
            cmd53_us = round(max(0.0, intercept), 3)
        else:
            cmd53_us = round(max(0.0, statistics.median(ys)), 3)

    def _med_or_default(key: str, default_val: float) -> float:
        arr = samples_obj.get(key)
        if arr:
            vals = [float(v) for v in arr]
            if any((not math.isfinite(v) or v < 0.0) for v in vals):
                raise ValueError(f"Invalid sample in {key}: {vals}")
            return round(statistics.median(vals), 3)
        return default_val

    return {
        "sdio_rate_mb_s": round(rate, 3),
        "sdio_cmd53_us": cmd53_us,
        "sdio_block_gap_us": block_gap_us,
        "sdio_turnaround_us": _med_or_default("turnaround_us_samples", float(samples_obj.get("sdio_turnaround_us", 3.0))),
        "sdio_chip_sched_us": _med_or_default("chip_sched_us_samples", float(samples_obj.get("sdio_chip_sched_us", 4.0))),
        "sdio_cfm_us": _med_or_default("cfm_us_samples", float(samples_obj.get("sdio_cfm_us", 15.0))),
        "sdio_cfm_policy": str(samples_obj.get("sdio_cfm_policy", "piggyback_hybrid")),
        "sdio_cfm_timeout_us": float(samples_obj.get("sdio_cfm_timeout_us", 300.0)),
        "sdio_cfm_low_credit_thresh": int(samples_obj.get("sdio_cfm_low_credit_thresh", 6)),
    }


def audit_elf_gate_g7(elf_path: Path) -> dict[str, Any]:
    """Pure-Python ELF32 section audit against U380 Gate G7 (64 KiB ILM + 24 KiB DLM static/stack)."""
    data = elf_path.read_bytes()
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise ValueError(f"Not a 32-bit little-endian ELF: {elf_path}")

    e_shoff = struct.unpack_from("<I", data, 32)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 46)
    if e_shoff == 0 or e_shnum == 0 or e_shentsize < 40:
        raise ValueError(f"ELF missing section headers: {elf_path}")

    shstr_off = e_shoff + e_shstrndx * e_shentsize
    shstr_file_off, shstr_size = struct.unpack_from("<II", data, shstr_off + 16)
    shstrtab = data[shstr_file_off:shstr_file_off + shstr_size]

    def _sec_name(off: int) -> str:
        end = shstrtab.find(b"\x00", off)
        return shstrtab[off:end].decode("ascii", errors="replace") if end >= 0 else ""

    ilm_bytes = 0
    ilm_end = ILM_BASE
    dlm_bytes = 0
    dlm_end = DLM_DATA_BASE
    overlap_fixed_dlm: list[str] = []
    sections: list[dict[str, Any]] = []

    SHF_ALLOC = 0x2
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, _sh_type, sh_flags, sh_addr, _sh_off, sh_size = struct.unpack_from("<IIIIII", data, off)
        if not (sh_flags & SHF_ALLOC) or sh_size == 0:
            continue
        name = _sec_name(sh_name)
        end_addr = sh_addr + sh_size
        sections.append({"name": name, "addr": f"0x{sh_addr:08x}", "size": sh_size})
        if ILM_BASE <= sh_addr < (ILM_BASE + ILM_SIZE):
            ilm_bytes += sh_size
            ilm_end = max(ilm_end, end_addr)
        elif DLM_BASE <= sh_addr < (DLM_BASE + 64 * 1024):
            if sh_addr < DLM_FIXED_END:
                overlap_fixed_dlm.append(f"{name}@0x{sh_addr:08x}+0x{sh_size:x}")
            dlm_bytes += sh_size
            dlm_end = max(dlm_end, end_addr)

    ilm_span = ilm_end - ILM_BASE
    dlm_span = dlm_end - DLM_DATA_BASE
    stack_headroom = DLM_DATA_SIZE - dlm_span
    ilm_ok = (ilm_span <= ILM_SIZE) and (ilm_bytes <= ILM_SIZE)
    dlm_ok = (dlm_span <= DLM_DATA_SIZE) and (stack_headroom >= DLM_MIN_STACK_HEADROOM) and (not overlap_fixed_dlm)
    return {
        "elf": str(elf_path.name),
        "ilm_bytes": ilm_bytes,
        "ilm_span": ilm_span,
        "ilm_limit": ILM_SIZE,
        "ilm_util_pct": round(100.0 * ilm_span / ILM_SIZE, 2),
        "dlm_static_bytes": dlm_bytes,
        "dlm_static_span": dlm_span,
        "dlm_data_limit": DLM_DATA_SIZE,
        "stack_headroom_bytes": stack_headroom,
        "min_stack_headroom": DLM_MIN_STACK_HEADROOM,
        "overlap_fixed_dlm": overlap_fixed_dlm,
        "gate_g7_ok": ilm_ok and dlm_ok,
        "sections": sections,
    }


def run_self_test() -> dict[str, Any]:
    """Run standalone self-test on official golden RX/TX captures and timing calibration."""
    from n22_sdio_replay import load_sdio_profile_json

    vecs = build_golden_sdio_vectors()
    r_rx = audit_cmd53_rx_capture(vecs["rx_576"].bus_bytes)
    r_tx_dw = audit_cmd53_tx_capture(vecs["tx_dw"].bus_bytes, "aic_dw_adma")
    r_tx_d40l = audit_cmd53_tx_capture(vecs["tx_d40l"].bus_bytes, "aic_d40l_adma")
    assert r_rx["ok"] and r_rx["data_frames"] == 2 and r_rx["total_l3_bytes"] == 361 and r_rx["messages"].get("0x12") == 1, r_rx
    assert r_tx_dw["ok"] and r_tx_dw["frame_count"] == 2 and r_tx_dw["valid_bytes"] == 436 and r_tx_dw["hostids"] == [1, 2], r_tx_dw
    assert r_tx_d40l["ok"] and r_tx_d40l["frame_count"] == 2 and r_tx_d40l["valid_bytes"] == 436 and r_tx_d40l["hostids"] == [1, 2], r_tx_d40l

    cal_in = {
        "sdio_rate_mb_s": 50.0,
        "cmd53_txns": [
            {"blocks": 1, "dur_us": 10.24 + 5.2},
            {"blocks": 4, "dur_us": 4 * 10.24 + 5.2 + 3 * 0.35},
            {"blocks": 8, "dur_us": 8 * 10.24 + 5.2 + 7 * 0.35},
        ],
        "turnaround_us_samples": [2.9, 3.1, 3.0],
        "chip_sched_us_samples": [3.8, 4.2, 4.0],
        "cfm_us_samples": [14.8, 15.2, 15.0],
        "sdio_cfm_policy": "piggyback_hybrid",
        "sdio_cfm_timeout_us": 300.0,
        "sdio_cfm_low_credit_thresh": 6,
    }
    prof = calibrate_profile_from_samples(cal_in)
    assert abs(prof["sdio_cmd53_us"] - 5.2) < 0.01 and abs(prof["sdio_block_gap_us"] - 0.35) < 0.01, prof

    with tempfile.TemporaryDirectory() as td:
        pfile = Path(td) / "cal_profile.json"
        pfile.write_text(json.dumps(prof, indent=2), encoding="utf-8")
        loaded = load_sdio_profile_json(str(pfile))
        assert loaded["sdio_cmd53_us"] == prof["sdio_cmd53_us"] and loaded["sdio_block_gap_us"] == prof["sdio_block_gap_us"]

    return {"rx": r_rx, "tx_dw": r_tx_dw, "tx_d40l": r_tx_d40l, "profile": prof}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rx-bin", type=Path, help="Audit a raw CMD53 RX binary capture")
    ap.add_argument("--tx-bin", type=Path, help="Audit a raw CMD53 TX binary capture")
    ap.add_argument("--chip-profile", choices=("aic_dw_adma", "aic_d40l_adma"), default="aic_d40l_adma")
    ap.add_argument("--timing-json", type=Path, help="Calibrate an sdio_profile.json from measured timing samples")
    ap.add_argument("--out-profile", type=Path, help="Write calibrated profile JSON to this path")
    ap.add_argument("--audit-elf", type=Path, help="Audit an RV32E ELF binary against U380 Gate G7 budgets")
    ap.add_argument("--self-test", action="store_true", help="Run built-in capture & calibration self-test")
    args = ap.parse_args()

    out: dict[str, Any] = {}
    if args.self_test:
        out["self_test"] = run_self_test()
    if args.rx_bin:
        out["rx"] = audit_cmd53_rx_capture(args.rx_bin.read_bytes())
    if args.tx_bin:
        out["tx"] = audit_cmd53_tx_capture(args.tx_bin.read_bytes(), chip_profile=args.chip_profile)
    if args.timing_json:
        prof = calibrate_profile_from_samples(json.loads(args.timing_json.read_text(encoding="utf-8")))
        out["profile"] = prof
        if args.out_profile:
            args.out_profile.write_text(json.dumps(prof, indent=2) + "\n", encoding="utf-8")
    if args.audit_elf:
        g7 = audit_elf_gate_g7(args.audit_elf)
        out["gate_g7"] = g7
        if not g7["gate_g7_ok"]:
            print(json.dumps(out, indent=2))
            return 1

    print(json.dumps(out, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
