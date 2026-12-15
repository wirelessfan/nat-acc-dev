#!/usr/bin/env python3
"""V0.9.6 Batch 2: Real-Board SDIO CMD53 Capture Auditor, Profile Calibrator & Gate G7 ELF Budget Checker.

Cross-platform pure-Python tool (Windows & Linux, zero external binary dependencies):
  1. Audit real-board or synthetic CMD53 RX/TX raw binary captures against AIC 8800DW / 8800D40L ADMA rules.
  2. Calibrate a `--sdio-profile-json` file from measured CMD53 timing samples aligned 1:1 with VP `transfer_ex`.
  3. Audit RV32EMAC ELF32 binaries (sections + PT_LOAD LMA/VMA) against U380 Gate G7 (64 KiB ILM + 24 KiB DLM).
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
EM_RISCV = 243
ILM_BASE = 0x00000000
ILM_SIZE = 64 * 1024  # 64 KiB
ILM_END = ILM_BASE + ILM_SIZE
DLM_BASE = 0x10000000
DLM_DATA_BASE = 0x1000A000  # 0x10000000..0x1000A000 is fixed/reserved DLM (SW cache, ctrl, scratch, SG banks, ping-pong)
DLM_DATA_SIZE = 24 * 1024  # 24 KiB (.data + .bss + stack)
DLM_DATA_END = DLM_DATA_BASE + DLM_DATA_SIZE
DLM_MIN_STACK_HEADROOM = 4096  # >= 4 KiB stack headroom required for N22 SDIO FW

VALID_CFM_POLICIES = {"per_batch", "coalesced", "piggyback", "piggyback_hybrid"}


def _check_finite_num(name: str, val: Any, allow_zero: bool = True) -> float:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        raise ValueError(f"Invalid numeric value for {name}: {val!r}")
    fval = float(val)
    if not math.isfinite(fval) or (fval <= 0.0 if not allow_zero else fval < 0.0):
        raise ValueError(f"Out-of-range value for {name}: {val!r}")
    return fval


def predict_cmd53_dur_us(profile: dict[str, Any], blocks: int, turnaround: bool = False) -> float:
    """Exact VP `SdioBus::transfer_ex` duration formula for a CMD53 transfer of `blocks` x 512B."""
    if blocks < 1:
        raise ValueError(f"blocks must be >= 1, got {blocks}")
    data_us = (blocks * SDIO_BLOCK_SIZE) / float(profile["sdio_rate_mb_s"])
    gap_us = float(profile["sdio_block_gap_us"]) * float(blocks - 1)
    ta_us = float(profile["sdio_turnaround_us"]) if turnaround else 0.0
    return (
        float(profile["sdio_cmd53_us"])
        + gap_us
        + float(profile["sdio_chip_sched_us"])
        + ta_us
        + data_us
    )


def audit_cmd53_rx_capture(raw: bytes) -> dict[str, Any]:
    """Audit a raw CMD53 RX 512B-aligned aggregate capture."""
    if not raw:
        return {
            "direction": "rx",
            "bus_bytes": 0,
            "blocks": 0,
            "block_aligned": False,
            "sha256": hashlib.sha256(b"").hexdigest(),
            "data_frames": 0,
            "total_l3_bytes": 0,
            "messages": {},
            "error_offset": 0,
            "error_reason": "empty RX capture",
            "ok": False,
        }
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
        return {
            "direction": "tx",
            "chip_profile": chip_profile,
            "bus_bytes": 0,
            "blocks": 0,
            "block_aligned": False,
            "valid_bytes": 0,
            "tail_pad_bytes": 0,
            "tail_pad_zero": False,
            "sha256": hashlib.sha256(b"").hexdigest(),
            "frame_count": 0,
            "total_l3_bytes": 0,
            "hostids": [],
            "error_offset": 0,
            "error_reason": "empty TX capture",
            "ok": False,
        }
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
    """Derive a validated `--sdio-profile-json` dict from measured real-board CMD53 timing samples.

    Aligns 1:1 with VP `SdioBus::transfer_ex`:
      dur_us = sdio_cmd53_us + sdio_chip_sched_us + (sdio_turnaround_us if turnaround else 0)
               + (blocks - 1) * sdio_block_gap_us + (blocks * 512) / sdio_rate_mb_s
    """
    if not isinstance(samples_obj, dict):
        raise ValueError("Timing samples JSON must be an object")

    rate = _check_finite_num("sdio_rate_mb_s", samples_obj.get("sdio_rate_mb_s", 50.0), allow_zero=False)

    def _med_or_default(sample_key: str, direct_key: str, default_val: float) -> float:
        arr = samples_obj.get(sample_key)
        if arr is not None:
            if not isinstance(arr, list) or not arr:
                raise ValueError(f"{sample_key} must be a non-empty list")
            vals = [_check_finite_num(sample_key, v, allow_zero=True) for v in arr]
            return round(statistics.median(vals), 3)
        return round(_check_finite_num(direct_key, samples_obj.get(direct_key, default_val), allow_zero=True), 3)

    turnaround_us = _med_or_default("turnaround_us_samples", "sdio_turnaround_us", 3.0)
    chip_sched_us = _med_or_default("chip_sched_us_samples", "sdio_chip_sched_us", 4.0)
    cfm_us = _med_or_default("cfm_us_samples", "sdio_cfm_us", 15.0)

    cmd53_us = _check_finite_num("sdio_cmd53_us", samples_obj.get("sdio_cmd53_us", 5.0), allow_zero=True)
    block_gap_us = _check_finite_num("sdio_block_gap_us", samples_obj.get("sdio_block_gap_us", 0.3), allow_zero=True)

    txns = samples_obj.get("cmd53_txns", [])
    if txns:
        if not isinstance(txns, list):
            raise ValueError("cmd53_txns must be a list")
        residuals: list[tuple[int, float]] = []
        prev_dir: str | None = None
        for t in txns:
            if not isinstance(t, dict) or "blocks" not in t or "dur_us" not in t:
                raise ValueError(f"Invalid cmd53_txn entry: {t!r}")
            raw_blks = t["blocks"]
            if isinstance(raw_blks, bool) or not isinstance(raw_blks, int) or raw_blks < 1:
                raise ValueError(f"Invalid cmd53_txn blocks: {t!r}")
            blks = raw_blks
            dur = _check_finite_num("cmd53_txns.dur_us", t["dur_us"], allow_zero=False)

            if "turnaround" in t:
                if not isinstance(t["turnaround"], bool):
                    raise ValueError(f"Invalid cmd53_txn turnaround flag: {t!r}")
                is_ta = t["turnaround"]
            elif "dir" in t:
                cur_dir = str(t["dir"]).lower()
                if cur_dir not in ("rx", "tx"):
                    raise ValueError(f"Invalid cmd53_txn dir: {t!r}")
                is_ta = (prev_dir is not None and cur_dir != prev_dir)
                prev_dir = cur_dir
            else:
                is_ta = False

            wire_us = (blks * SDIO_BLOCK_SIZE) / rate
            fixed_sched_us = chip_sched_us + (turnaround_us if is_ta else 0.0)
            overhead = dur - wire_us - fixed_sched_us
            residuals.append((blks, overhead))

        xs = [float(b - 1) for b, _ in residuals]
        ys = [ov for _, ov in residuals]
        if len(residuals) >= 2 and (max(xs) > min(xs)):
            mx = sum(xs) / len(xs)
            my = sum(ys) / len(ys)
            denom = sum((x - mx) ** 2 for x in xs)
            slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / denom
            intercept = my - slope * mx
            if slope < -1e-6 or intercept < -1e-6:
                raise ValueError(
                    f"Inconsistent CMD53 timing samples after subtracting wire+sched+turnaround: "
                    f"fitted sdio_cmd53_us={intercept:.4f}, sdio_block_gap_us={slope:.4f}"
                )
            block_gap_us = round(max(0.0, slope), 3)
            cmd53_us = round(max(0.0, intercept), 3)
        else:
            ys_single = [ov - float(b - 1) * block_gap_us for b, ov in residuals]
            med_ov = statistics.median(ys_single)
            if med_ov < -1e-6:
                raise ValueError(
                    f"Inconsistent CMD53 timing samples: overhead after wire+sched+turnaround+block_gap is negative ({med_ov:.4f} us)"
                )
            cmd53_us = round(max(0.0, med_ov), 3)

    policy = samples_obj.get("sdio_cfm_policy", "piggyback_hybrid")
    if not isinstance(policy, str) or policy not in VALID_CFM_POLICIES:
        raise ValueError(f"Invalid sdio_cfm_policy: {policy!r}")

    cfm_timeout_us = _check_finite_num("sdio_cfm_timeout_us", samples_obj.get("sdio_cfm_timeout_us", 300.0), allow_zero=True)
    raw_low_cr = samples_obj.get("sdio_cfm_low_credit_thresh", 6)
    if isinstance(raw_low_cr, bool) or not isinstance(raw_low_cr, int) or raw_low_cr < 0:
        raise ValueError(f"Invalid sdio_cfm_low_credit_thresh: {raw_low_cr!r}")

    return {
        "sdio_rate_mb_s": round(rate, 3),
        "sdio_cmd53_us": cmd53_us,
        "sdio_block_gap_us": block_gap_us,
        "sdio_turnaround_us": turnaround_us,
        "sdio_chip_sched_us": chip_sched_us,
        "sdio_cfm_us": cfm_us,
        "sdio_cfm_policy": policy,
        "sdio_cfm_timeout_us": round(cfm_timeout_us, 3),
        "sdio_cfm_low_credit_thresh": raw_low_cr,
    }


def _in_ilm(addr: int, end_addr: int) -> bool:
    return ILM_BASE <= addr and end_addr <= ILM_END


def _in_dlm_data(addr: int, end_addr: int) -> bool:
    return DLM_DATA_BASE <= addr and end_addr <= DLM_DATA_END


def _overlaps_fixed_dlm(addr: int, end_addr: int) -> bool:
    return max(addr, DLM_BASE) < min(end_addr, DLM_DATA_BASE)


def audit_elf_gate_g7(elf_path: Path) -> dict[str, Any]:
    """Pure-Python ELF32 section + PT_LOAD audit against U380 Gate G7 (64 KiB ILM + 24 KiB DLM static/stack)."""
    data = elf_path.read_bytes()
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise ValueError(f"Not a 32-bit little-endian ELF: {elf_path}")

    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != EM_RISCV:
        raise ValueError(f"ELF is not RISC-V (e_machine={e_machine}): {elf_path}")

    e_phoff, e_shoff = struct.unpack_from("<II", data, 28)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 42)
    if e_shoff == 0 or e_shnum == 0 or e_shentsize < 40:
        raise ValueError(f"ELF missing section headers: {elf_path}")
    if e_shoff + e_shnum * e_shentsize > len(data) or e_shstrndx >= e_shnum:
        raise ValueError(f"ELF section header table out of file bounds: {elf_path}")
    if e_phnum > 0 and (e_phoff == 0 or e_phentsize < 32 or e_phoff + e_phnum * e_phentsize > len(data)):
        raise ValueError(f"ELF program header table out of file bounds: {elf_path}")

    shstr_off = e_shoff + e_shstrndx * e_shentsize
    shstr_file_off, shstr_size = struct.unpack_from("<II", data, shstr_off + 16)
    if shstr_file_off + shstr_size > len(data):
        raise ValueError(f"ELF shstrtab out of file bounds: {elf_path}")
    shstrtab = data[shstr_file_off:shstr_file_off + shstr_size]

    def _sec_name(off: int) -> str:
        end = shstrtab.find(b"\x00", off)
        return shstrtab[off:end].decode("ascii", errors="replace") if end >= 0 else ""

    ilm_bytes = 0
    ilm_end = ILM_BASE
    dlm_bytes = 0
    dlm_end = DLM_DATA_BASE
    overlap_fixed_dlm: list[str] = []
    out_of_bounds_sections: list[str] = []
    out_of_bounds_segments: list[str] = []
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

        if _overlaps_fixed_dlm(sh_addr, end_addr):
            overlap_fixed_dlm.append(f"{name}@0x{sh_addr:08x}+0x{sh_size:x}")
            if end_addr > DLM_DATA_BASE:
                dlm_bytes += sh_size
                dlm_end = max(dlm_end, end_addr)
        elif _in_ilm(sh_addr, end_addr):
            ilm_bytes += sh_size
            ilm_end = max(ilm_end, end_addr)
        elif _in_dlm_data(sh_addr, end_addr):
            dlm_bytes += sh_size
            dlm_end = max(dlm_end, end_addr)
        else:
            # Section overflows ILM/DLM_DATA or sits in an unmapped/illegal memory region
            if ILM_BASE <= sh_addr < ILM_END:
                ilm_bytes += sh_size
                ilm_end = max(ilm_end, end_addr)
            elif DLM_DATA_BASE <= sh_addr < DLM_DATA_END:
                dlm_bytes += sh_size
                dlm_end = max(dlm_end, end_addr)
            out_of_bounds_sections.append(f"{name}@0x{sh_addr:08x}+0x{sh_size:x}")

    PT_LOAD = 1
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, _p_off, p_vaddr, p_paddr, p_filesz, p_memsz, _p_flags, _p_align = struct.unpack_from("<IIIIIIII", data, off)
        if p_type != PT_LOAD or p_memsz == 0:
            continue
        vma_end = p_vaddr + p_memsz
        if _overlaps_fixed_dlm(p_vaddr, vma_end):
            overlap_fixed_dlm.append(f"PT_LOAD[{i}].vma@0x{p_vaddr:08x}+0x{p_memsz:x}")
            if vma_end > DLM_DATA_BASE:
                dlm_end = max(dlm_end, vma_end)
        elif _in_ilm(p_vaddr, vma_end):
            ilm_end = max(ilm_end, vma_end)
        elif _in_dlm_data(p_vaddr, vma_end):
            dlm_end = max(dlm_end, vma_end)
        else:
            if ILM_BASE <= p_vaddr < ILM_END:
                ilm_end = max(ilm_end, vma_end)
            elif DLM_DATA_BASE <= p_vaddr < DLM_DATA_END:
                dlm_end = max(dlm_end, vma_end)
            out_of_bounds_segments.append(f"PT_LOAD[{i}].vma@0x{p_vaddr:08x}+0x{p_memsz:x}")
        if p_filesz > 0:
            lma_end = p_paddr + p_filesz
            if _in_ilm(p_paddr, lma_end):
                ilm_end = max(ilm_end, lma_end)
            elif _in_dlm_data(p_paddr, lma_end):
                dlm_end = max(dlm_end, lma_end)
            else:
                if ILM_BASE <= p_paddr < ILM_END:
                    ilm_end = max(ilm_end, lma_end)
                elif DLM_DATA_BASE <= p_paddr < DLM_DATA_END:
                    dlm_end = max(dlm_end, lma_end)
                out_of_bounds_segments.append(f"PT_LOAD[{i}].lma@0x{p_paddr:08x}+0x{p_filesz:x}")

    ilm_span = ilm_end - ILM_BASE
    dlm_span = dlm_end - DLM_DATA_BASE
    stack_headroom = DLM_DATA_SIZE - dlm_span
    ilm_ok = (ilm_bytes > 0) and (ilm_span <= ILM_SIZE) and (ilm_bytes <= ILM_SIZE)
    dlm_ok = (dlm_span <= DLM_DATA_SIZE) and (stack_headroom >= DLM_MIN_STACK_HEADROOM) and (not overlap_fixed_dlm)
    bounds_ok = (not out_of_bounds_sections) and (not out_of_bounds_segments)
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
        "out_of_bounds_sections": out_of_bounds_sections,
        "out_of_bounds_segments": out_of_bounds_segments,
        "gate_g7_ok": ilm_ok and dlm_ok and bounds_ok,
        "sections": sections,
    }


def run_self_test() -> dict[str, Any]:
    """Run standalone self-test on official golden RX/TX captures and VP-aligned timing calibration."""
    from n22_sdio_replay import load_sdio_profile_json

    vecs = build_golden_sdio_vectors()
    r_rx = audit_cmd53_rx_capture(vecs["rx_576"].bus_bytes)
    r_tx_dw = audit_cmd53_tx_capture(vecs["tx_dw"].bus_bytes, "aic_dw_adma")
    r_tx_d40l = audit_cmd53_tx_capture(vecs["tx_d40l"].bus_bytes, "aic_d40l_adma")
    assert r_rx["ok"] and r_rx["data_frames"] == 2 and r_rx["total_l3_bytes"] == 361 and r_rx["messages"].get("0x12") == 1, r_rx
    assert r_tx_dw["ok"] and r_tx_dw["frame_count"] == 2 and r_tx_dw["valid_bytes"] == 436 and r_tx_dw["hostids"] == [1, 2], r_tx_dw
    assert r_tx_d40l["ok"] and r_tx_d40l["frame_count"] == 2 and r_tx_d40l["valid_bytes"] == 436 and r_tx_d40l["hostids"] == [1, 2], r_tx_d40l

    # Ground-truth VP `transfer_ex` timing: dur = cmd53 + chip_sched + (turnaround if switched) + (blks-1)*gap + blks*512/rate
    gt_rate = 50.0
    gt_cmd53 = 5.2
    gt_gap = 0.35
    gt_sched = 4.0
    gt_ta = 3.0
    cal_in = {
        "sdio_rate_mb_s": gt_rate,
        "cmd53_txns": [
            {"blocks": 1, "dir": "rx", "dur_us": (1 * 512 / gt_rate) + gt_cmd53 + gt_sched},
            {"blocks": 4, "dir": "tx", "dur_us": (4 * 512 / gt_rate) + gt_cmd53 + gt_sched + gt_ta + 3 * gt_gap},
            {"blocks": 8, "dir": "tx", "dur_us": (8 * 512 / gt_rate) + gt_cmd53 + gt_sched + 7 * gt_gap},
        ],
        "turnaround_us_samples": [2.9, 3.1, 3.0],
        "chip_sched_us_samples": [3.8, 4.2, 4.0],
        "cfm_us_samples": [14.8, 15.2, 15.0],
        "sdio_cfm_policy": "piggyback_hybrid",
        "sdio_cfm_timeout_us": 300.0,
        "sdio_cfm_low_credit_thresh": 6,
    }
    prof = calibrate_profile_from_samples(cal_in)
    assert abs(prof["sdio_cmd53_us"] - gt_cmd53) < 0.01 and abs(prof["sdio_block_gap_us"] - gt_gap) < 0.01, prof
    # Verify zero replay deviation against VP `transfer_ex` formula
    prev_dir = None
    for t in cal_in["cmd53_txns"]:
        is_ta = prev_dir is not None and t["dir"] != prev_dir
        prev_dir = t["dir"]
        pred = predict_cmd53_dur_us(prof, t["blocks"], turnaround=is_ta)
        assert abs(pred - t["dur_us"]) < 0.01, f"Replay deviation: pred={pred}, measured={t['dur_us']}"

    # Single-block-count calibration must subtract (blocks - 1) * block_gap_us so replay matches exactly
    single_blk_in = {
        "sdio_rate_mb_s": 50.0,
        "cmd53_txns": [{"blocks": 4, "dur_us": 45.96}],
        "sdio_chip_sched_us": 4.0,
        "sdio_block_gap_us": 0.3,
    }
    prof_single = calibrate_profile_from_samples(single_blk_in)
    pred_single = predict_cmd53_dur_us(prof_single, 4, turnaround=False)
    assert abs(pred_single - 45.96) < 0.01, f"Single-block replay deviation: pred={pred_single}, prof={prof_single}"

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
    failed = False
    try:
        if args.self_test:
            out["self_test"] = run_self_test()
        if args.rx_bin:
            rx_res = audit_cmd53_rx_capture(args.rx_bin.read_bytes())
            out["rx"] = rx_res
            if not rx_res["ok"]:
                failed = True
        if args.tx_bin:
            tx_res = audit_cmd53_tx_capture(args.tx_bin.read_bytes(), chip_profile=args.chip_profile)
            out["tx"] = tx_res
            if not tx_res["ok"]:
                failed = True
        if args.timing_json:
            prof = calibrate_profile_from_samples(json.loads(args.timing_json.read_text(encoding="utf-8")))
            out["profile"] = prof
            if args.out_profile:
                args.out_profile.write_text(json.dumps(prof, indent=2) + "\n", encoding="utf-8")
        if args.audit_elf:
            g7 = audit_elf_gate_g7(args.audit_elf)
            out["gate_g7"] = g7
            if not g7["gate_g7_ok"]:
                failed = True
    except Exception as exc:
        out["error"] = str(exc)
        print(json.dumps(out, indent=2))
        return 1

    print(json.dumps(out, indent=2))
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
