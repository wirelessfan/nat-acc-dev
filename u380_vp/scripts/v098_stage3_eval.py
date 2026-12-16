#!/usr/bin/env python3
"""V0.9.8 Stage 3: Unified, replayable 3-way evaluation harness.

Compares the exact same SDIO product ELF and exact same deterministic scenario JSON
across three hardware profiles:
  - natacc_target   (baseline legacy DMA1 + legacy DMA2)
  - natacc_cmdq     (CMD/RSP async DMA1 + legacy DMA2)
  - natacc_cmdq_dw  (CMD/RSP async DMA1 + native 4-ch DW AXI DMAC)

Coverage groups (9 groups, 38 unique cases, 210 profile x opt runs):
  - normal_load     : T1 delay-ACK, T1 per-pkt ACK, T2, T3, T4 297B, T4 256-flow miss
  - topology        : Pure L3, USB only, D40L SDIO only, DW 25MB/s chip corner
  - dma2_modes      : SYNC / ASYNC / HW_SG exact-byte 3-way parity
  - cache_scale     : Cold start, warmed steady-state (warmup excluded), same-set conflict,
                      64 / 128 / 256 / 512 flow scaling
  - micro_timing    : tick=0 first/tail WFI, Q1 40us boundary, Q1 80us full-wire overlap,
                      Pass0 mid-drain ctrl_inv same-flow order, mixed USB <100us isolation
  - slow_path       : PUNT cap 1 / 4 / 32 with N45 1ms/pkt service + mixed fast-path closure
  - sustained       : 20 ms / 100 ms / 500 ms T2 sustained + 100 ms T4 256f overload tail-growth
  - resource_sweep  : cmdq_max_inflight = 1 / 2 / 4 / 8 / 16 under bursty miss load
  - negative_faults : Explicit expected-fault DMA2 AXI error isolation & abort closure
"""

from __future__ import annotations

import argparse
import copy
import csv
import dataclasses
import hashlib
import ipaddress
import json
import os
import platform
import shutil
import struct
import subprocess
import sys
import time
from collections import Counter, defaultdict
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
    _make_dl_tcp,
)
from n22_sdio_replay import (  # noqa: E402
    DP_PORT_USB_RNDIS,
    DP_PORT_WIFI_SDIO,
    WAN_IP_STR,
    _make_flow_setup,
    build_sdio_fw,
    encode_wan_port,
    expected_dnat,
    expected_snat,
    generate_traffic_scenario,
    make_static_rules,
    tcp_packet,
)
from rndis_models import decode_rndis_rx_aggregate  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402
from sdio_models import (  # noqa: E402
    decode_sdio_rx_aggregate,
    decode_sdio_tx_adma_aggregate,
)

DP_PORT_DTD = 0
ALL_PROFILES = ("natacc_target", "natacc_cmdq", "natacc_cmdq_dw")
CMDQ_PROFILES = ("natacc_cmdq", "natacc_cmdq_dw")
ALL_OPTS = ("O2", "Os")
WAN_PORT_BASE = 32768

# Action codes from include/n22_sdio_abi.h (SDI1_ACT_*)
ACT_UL_DMA_HIT = 1
ACT_UL_CACHE_HIT = 2
ACT_DL_DMA_HIT = 6
ACT_DL_CACHE_HIT = 7
ACT_DMA_ERR = 14


@dataclasses.dataclass
class ExpectedFrame:
    frame_id: int
    direction: str  # "UL" | "DL" | "PUNT"
    port: int       # 0=DTD/PureL3, 1=USB, 2=SDIO
    flow_idx: int   # -1 for PUNT
    l3_bytes: bytes
    arrival_us: float


@dataclasses.dataclass
class ScenarioOracle:
    ul_expected: dict[int, ExpectedFrame]
    dl_expected: dict[int, ExpectedFrame]
    punt_expected: dict[int, ExpectedFrame]
    dl_flow_order: dict[tuple[int, int], list[int]]  # (port, flow_idx) -> ordered frame_ids
    ul_flow_order: dict[int, list[int]]              # flow_idx -> ordered frame_ids
    dl_arrival_us: dict[int, float]
    offered: dict[str, Any]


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
    warmup_frac: float = 0.0
    thresholds: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)
    custom_validator: Callable[[dict[str, Any], str, str, dict[str, Any], ScenarioOracle], list[dict[str, Any]]] | None = None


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

    return {
        "head": _run(["git", "rev-parse", "HEAD"]),
        "branch": _run(["git", "rev-parse", "--abbrev-ref", "HEAD"]),
        "dirty": bool(_run(["git", "status", "--porcelain"])),
    }


def get_compiler_info() -> dict[str, str]:
    try:
        gcc = str(rv32_compiler())
        cp = subprocess.run([gcc, "--version"], capture_output=True, text=True, check=True)
        first_line = cp.stdout.splitlines()[0].strip() if cp.stdout else "unknown"
        return {"path": gcc, "version": first_line}
    except Exception as exc:
        return {"path": "unknown", "version": f"error: {exc}"}


# ---------------------------------------------------------------------------
# Independent Input Decoder, Offered-Load Accounting & Full-Path NAT Oracle
# ---------------------------------------------------------------------------

def _decode_ul_aggregate_l3(agg: dict[str, Any]) -> list[bytes]:
    """Decode actual L3 IPv4 packets from a scenario UL aggregate (Pure L3 / RNDIS / SDIO)."""
    if "l3_hex" in agg:
        return [bytes.fromhex(hx) for hx in agg["l3_hex"]]
    if "wire_hex" in agg:
        wire = bytes.fromhex(agg["wire_hex"])
        src_port = int(agg.get("src_port", DP_PORT_DTD))
        if src_port == DP_PORT_DTD:
            out: list[bytes] = []
            pos = 0
            while pos < len(wire):
                if pos + 4 > len(wire):
                    raise ValueError(f"Truncated Pure-L3 UL length prefix at offset {pos}")
                n = int.from_bytes(wire[pos : pos + 4], "little")
                if n < 20 or pos + 4 + n > len(wire):
                    raise ValueError(f"Invalid Pure-L3 UL frame length {n} at offset {pos}")
                out.append(wire[pos + 4 : pos + 4 + n])
                pos += 4 + ((n + 3) // 4) * 4
            return out
        if src_port == DP_PORT_USB_RNDIS:
            dec = decode_rndis_rx_aggregate(wire)
            if dec.error_offset is not None:
                raise ValueError(f"UL RNDIS decode error at offset {dec.error_offset}")
            return [f.l3_bytes for f in dec.frames]
        if src_port == DP_PORT_WIFI_SDIO:
            dec = decode_sdio_rx_aggregate(wire)
            if dec.error_offset is not None:
                raise ValueError(f"UL SDIO RX decode error at offset {dec.error_offset}")
            return [f.l3_bytes for f in dec.frames]
        raise ValueError(f"Unsupported UL src_port={src_port}")
    raise ValueError(f"UL aggregate missing l3_hex/wire_hex: keys={sorted(agg.keys())}")


def compute_offered_stats(sc: dict[str, Any]) -> dict[str, Any]:
    """Compute true offered L3 frame/byte load using original per-frame arrival timestamps."""
    ul_frames = 0
    ul_bytes = 0
    dl_frames = 0
    dl_bytes = 0
    orig_times_us: list[float] = []
    agg_times_us: list[float] = []

    for agg in sc.get("ul_aggregates", []):
        arr = float(agg.get("arrival_us", 0.0))
        agg_times_us.append(arr)
        l3_list = _decode_ul_aggregate_l3(agg)
        ul_frames += len(l3_list)
        ul_bytes += sum(len(p) for p in l3_list)
        f_arrs = agg.get("frame_arrivals_us")
        if f_arrs:
            orig_times_us.extend(float(t) for t in f_arrs)
        else:
            orig_times_us.extend([arr] * max(1, len(l3_list)))

    for b in sc.get("dl_batches", []):
        arr = float(b.get("arrival_us", 0.0))
        agg_times_us.append(arr)
        l3_list = [bytes.fromhex(hx) for hx in b.get("l3_hex", [])]
        dl_frames += len(l3_list)
        dl_bytes += sum(len(p) for p in l3_list)
        f_arrs = b.get("frame_arrivals_us")
        if f_arrs:
            orig_times_us.extend(float(t) for t in f_arrs)
        else:
            orig_times_us.extend([arr] * max(1, len(l3_list)))

    t_min = min(orig_times_us) if orig_times_us else 0.0
    t_max = max(orig_times_us) if orig_times_us else 0.0
    offer_span_us = (t_max - t_min) if t_max > t_min else 0.0
    agg_span_us = (max(agg_times_us) - min(agg_times_us)) if len(agg_times_us) >= 2 else 0.0
    total_bytes = ul_bytes + dl_bytes
    return {
        "offered_ul_frames": ul_frames,
        "offered_dl_frames": dl_frames,
        "offered_total_frames": ul_frames + dl_frames,
        "offered_ul_l3_bytes": ul_bytes,
        "offered_dl_l3_bytes": dl_bytes,
        "offered_total_l3_bytes": total_bytes,
        "offered_span_us": offer_span_us,
        "offered_agg_span_us": agg_span_us,
        "offered_total_mbps": (total_bytes * 8.0) / offer_span_us if total_bytes > 0 and offer_span_us > 0.0 else 0.0,
    }


def _parse_ipv4_5tuple(l3: bytes) -> tuple[int, int, int, int, int, int]:
    """Return (ttl, proto_id, src_ip_u32, src_port, dst_ip_u32, dst_port)."""
    if len(l3) < 28 or (l3[0] >> 4) != 4:
        raise ValueError(f"Invalid IPv4 packet len={len(l3)}")
    ihl = (l3[0] & 0x0F) * 4
    ttl = l3[8]
    ip_proto = l3[9]
    proto_id = 1 if ip_proto == 6 else (2 if ip_proto == 17 else 0)
    src_ip, dst_ip = struct.unpack_from("!II", l3, 12)
    src_port, dst_port = struct.unpack_from("!HH", l3, ihl)
    return ttl, proto_id, src_ip, src_port, dst_ip, dst_port


def build_scenario_oracle(sc: dict[str, Any]) -> ScenarioOracle:
    """Independently derive expected UL, DL, PUNT L3 bytes and per-flow wire order from input scenario."""
    offered = compute_offered_stats(sc)
    flows = sc.get("flows", [])
    ul_flow_map: dict[tuple[int, int, int, int, int], dict[str, Any]] = {}
    dl_flow_map: dict[tuple[int, int, int, int], dict[str, Any]] = {}
    for f in flows:
        ul_key = (
            int(f["proto"]),
            int(f["lan_ip"]),
            int(f["lan_port"]),
            int(f["remote_ip"]),
            int(f["remote_port"]),
        )
        ul_flow_map[ul_key] = f
        wan_port = encode_wan_port(int(f["idx"]), int(f["port_gen"]))
        dl_key = (int(f["proto"]), int(f["remote_ip"]), int(f["remote_port"]), wan_port)
        dl_flow_map[dl_key] = f

    ul_expected: dict[int, ExpectedFrame] = {}
    dl_expected: dict[int, ExpectedFrame] = {}
    punt_expected: dict[int, ExpectedFrame] = {}
    dl_flow_order: dict[tuple[int, int], list[int]] = defaultdict(list)
    ul_flow_order: dict[int, list[int]] = defaultdict(list)
    dl_arrival_us: dict[int, float] = {}

    for agg in sc.get("ul_aggregates", []):
        base_fid = int(agg["first_frame_id"])
        l3_list = _decode_ul_aggregate_l3(agg)
        f_arrs = agg.get("frame_arrivals_us") or [float(agg.get("arrival_us", 0.0))] * len(l3_list)
        for i, l3 in enumerate(l3_list):
            fid = base_fid + i
            arr = float(f_arrs[i]) if i < len(f_arrs) else float(agg.get("arrival_us", 0.0))
            ttl, proto_id, src_ip, src_port, dst_ip, dst_port = _parse_ipv4_5tuple(l3)
            if ttl <= 1:
                punt_expected[fid] = ExpectedFrame(fid, "PUNT", DP_PORT_DTD, -1, l3, arr)
                continue
            fl = ul_flow_map.get((proto_id, src_ip, src_port, dst_ip, dst_port))
            if fl is None:
                punt_expected[fid] = ExpectedFrame(fid, "PUNT", DP_PORT_DTD, -1, l3, arr)
                continue
            wan_port = encode_wan_port(int(fl["idx"]), int(fl["port_gen"]))
            exp_l3 = expected_snat(l3, WAN_IP_STR, wan_port)
            ul_expected[fid] = ExpectedFrame(fid, "UL", DP_PORT_DTD, int(fl["idx"]), exp_l3, arr)
            ul_flow_order[int(fl["idx"])].append(fid)

    for b in sc.get("dl_batches", []):
        base_fid = int(b["first_frame_id"])
        l3_list = [bytes.fromhex(hx) for hx in b.get("l3_hex", [])]
        f_arrs = b.get("frame_arrivals_us") or [float(b.get("arrival_us", 0.0))] * len(l3_list)
        for i, l3 in enumerate(l3_list):
            fid = base_fid + i
            arr = float(f_arrs[i]) if i < len(f_arrs) else float(b.get("arrival_us", 0.0))
            dl_arrival_us[fid] = arr
            ttl, proto_id, src_ip, src_port, _dst_ip, dst_port = _parse_ipv4_5tuple(l3)
            if ttl <= 1:
                punt_expected[fid] = ExpectedFrame(fid, "PUNT", DP_PORT_DTD, -1, l3, arr)
                continue
            fl = dl_flow_map.get((proto_id, src_ip, src_port, dst_port))
            if fl is None:
                punt_expected[fid] = ExpectedFrame(fid, "PUNT", DP_PORT_DTD, -1, l3, arr)
                continue
            idx = int(fl["idx"])
            eport = int(fl["dst_port"])
            exp_l3 = expected_dnat(l3, str(ipaddress.IPv4Address(int(fl["lan_ip"]))), int(fl["lan_port"]))
            dl_expected[fid] = ExpectedFrame(fid, "DL", eport, idx, exp_l3, arr)
            dl_flow_order[(eport, idx)].append(fid)

    return ScenarioOracle(
        ul_expected=ul_expected,
        dl_expected=dl_expected,
        punt_expected=punt_expected,
        dl_flow_order=dict(dl_flow_order),
        ul_flow_order=dict(ul_flow_order),
        dl_arrival_us=dl_arrival_us,
        offered=offered,
    )


def decode_all_dl_outputs(res: dict[str, Any], sdio_chip_profile: int = 1) -> list[tuple[int, int, bytes, float]]:
    """Decode ALL non-aborted DL TX completions (Pure L3 + USB RNDIS + SDIO ADMA).

    Returns ordered list of (egress_port, frame_id, l3_bytes, t_egress_done_us).
    Raises ValueError on any wire framing corruption or frame_ids count mismatch.
    """
    out: list[tuple[int, int, bytes, float]] = []
    for tx in res.get("tx_completions", []):
        port = int(tx.get("egress_port", 0))
        if port & 0x80:
            continue
        raw = bytes.fromhex(tx["wire_hex"])
        fids = [int(x) for x in tx.get("frame_ids", [])]
        t_done = float(tx.get("t_egress_done_us", 0.0))
        frames: list[bytes] = []
        if port == DP_PORT_DTD:
            valid = raw[: int(tx.get("valid_bytes", len(raw)))]
            pos = 0
            while pos < len(valid):
                if pos + 20 > len(valid) or (valid[pos] >> 4) != 4:
                    raise ValueError(f"Pure-L3 DL decode error at offset {pos} (req={tx.get('req_id')})")
                l3_len = int.from_bytes(valid[pos + 2 : pos + 4], "big")
                if l3_len < 20 or pos + l3_len > len(valid):
                    raise ValueError(f"Pure-L3 DL invalid length {l3_len} at offset {pos} (req={tx.get('req_id')})")
                frames.append(valid[pos : pos + l3_len])
                pos += (l3_len + 3) & ~3
        elif port == DP_PORT_USB_RNDIS:
            dec = decode_rndis_rx_aggregate(raw[: int(tx["valid_bytes"])])
            if dec.error_offset is not None:
                raise ValueError(f"USB RNDIS decode error at offset {dec.error_offset} (req={tx.get('req_id')})")
            frames = [f.l3_bytes for f in dec.frames]
        elif port == DP_PORT_WIFI_SDIO:
            cprof = "aic_dw_adma" if int(sdio_chip_profile) == 0 else "aic_d40l_adma"
            dec = decode_sdio_tx_adma_aggregate(raw, profile=cprof)
            if dec.error_offset is not None:
                raise ValueError(f"SDIO ADMA decode error at offset {dec.error_offset} (req={tx.get('req_id')})")
            frames = [f.l3_bytes for f in dec.frames]
        else:
            raise ValueError(f"Unknown egress_port={port} (req={tx.get('req_id')})")

        if len(frames) != len(fids):
            raise ValueError(
                f"Decoded frame count {len(frames)} != frame_ids count {len(fids)} "
                f"(port={port}, req={tx.get('req_id')})"
            )
        for fid, l3 in zip(fids, frames):
            out.append((port, fid, l3, t_done))
    return out


def verify_run_against_oracle(
    spec: CaseSpec,
    res: dict[str, Any],
    oracle: ScenarioOracle,
    profile: str,
    opt: str,
    sdio_chip_profile: int = 1,
) -> list[dict[str, Any]]:
    """Verify UL, DL (all 3 egress ports), PUNT exact bytes and per-flow wire order against input oracle."""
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
            "reason": "" if passed else reason,
        })

    # 1. UL exact-byte & count verification
    dtd_map_raw = res.get("dtd_l3_hex") or {}
    actual_ul = {int(k): bytes.fromhex(v) for k, v in dtd_map_raw.items()}
    ul_mismatch = 0
    ul_first_err = ""
    if not spec.is_negative:
        if len(actual_ul) != len(oracle.ul_expected) or int(res.get("ul_fwd_frames", -1)) != len(oracle.ul_expected):
            ul_mismatch += 1
            ul_first_err = (
                f"UL count mismatch: dtd_l3_hex={len(actual_ul)}, ul_fwd_frames={res.get('ul_fwd_frames')}, "
                f"expected={len(oracle.ul_expected)}"
            )
        for fid, exp in oracle.ul_expected.items():
            got = actual_ul.get(fid)
            if got != exp.l3_bytes:
                ul_mismatch += 1
                if not ul_first_err:
                    ul_first_err = f"UL frame_id={fid} byte mismatch (got_len={len(got) if got else None}, exp_len={len(exp.l3_bytes)})"
    else:
        for fid, got in actual_ul.items():
            exp = oracle.ul_expected.get(fid)
            if exp is None or got != exp.l3_bytes:
                ul_mismatch += 1
                if not ul_first_err:
                    ul_first_err = f"UL negative-case frame_id={fid} unexpected or corrupted"
    _add(
        "oracle_ul_exact_bytes",
        f"exact match ({len(oracle.ul_expected)} UL frames)" if not spec.is_negative else "all emitted UL frames exact",
        f"matched={len(actual_ul)}/{len(oracle.ul_expected)}, mismatches={ul_mismatch}",
        ul_mismatch == 0,
        ul_first_err,
    )

    # 2. DL decode + exact-byte + port + per-flow wire-order verification (Pure L3 + USB + SDIO)
    try:
        decoded_dl = decode_all_dl_outputs(res, sdio_chip_profile=sdio_chip_profile)
    except Exception as exc:
        _add("oracle_dl_exact_bytes", "decodable & byte-exact", "decode_error", False, str(exc))
        _add("oracle_dl_per_flow_order", "strict per-flow FIFO", "decode_error", False, str(exc))
        decoded_dl = []
    else:
        dl_mismatch = 0
        dl_first_err = ""
        seen_dl_fids: set[int] = set()
        actual_flow_order: dict[tuple[int, int], list[int]] = defaultdict(list)

        for port, fid, l3, _t_done in decoded_dl:
            if fid in seen_dl_fids:
                dl_mismatch += 1
                if not dl_first_err:
                    dl_first_err = f"Duplicate DL frame_id={fid} emitted"
                continue
            seen_dl_fids.add(fid)
            exp = oracle.dl_expected.get(fid)
            if exp is None:
                dl_mismatch += 1
                if not dl_first_err:
                    dl_first_err = f"Unexpected DL frame_id={fid} on port={port}"
                continue
            if port != exp.port or l3 != exp.l3_bytes:
                dl_mismatch += 1
                if not dl_first_err:
                    dl_first_err = (
                        f"DL frame_id={fid} mismatch: port={port} (exp {exp.port}), "
                        f"len={len(l3)} (exp {len(exp.l3_bytes)})"
                    )
                continue
            actual_flow_order[(port, exp.flow_idx)].append(fid)

        if not spec.is_negative:
            if len(decoded_dl) != len(oracle.dl_expected) or int(res.get("dl_fwd_frames", -1)) != len(oracle.dl_expected):
                dl_mismatch += 1
                if not dl_first_err:
                    dl_first_err = (
                        f"DL count mismatch: decoded={len(decoded_dl)}, dl_fwd_frames={res.get('dl_fwd_frames')}, "
                        f"expected={len(oracle.dl_expected)}"
                    )
            missing = len(oracle.dl_expected) - len(seen_dl_fids)
            if missing > 0:
                dl_mismatch += missing
                if not dl_first_err:
                    dl_first_err = f"Missing {missing} expected DL frames"

        _add(
            "oracle_dl_exact_bytes",
            f"exact match ({len(oracle.dl_expected)} DL frames)" if not spec.is_negative else "all non-aborted DL frames exact",
            f"decoded={len(decoded_dl)}/{len(oracle.dl_expected)}, mismatches={dl_mismatch}",
            dl_mismatch == 0,
            dl_first_err,
        )

        order_errs = 0
        order_first_err = ""
        if not spec.is_negative:
            for key, exp_seq in oracle.dl_flow_order.items():
                got_seq = actual_flow_order.get(key, [])
                if got_seq != exp_seq:
                    order_errs += 1
                    if not order_first_err:
                        order_first_err = f"Flow {key} wire order mismatch: got={got_seq[:6]} vs exp={exp_seq[:6]}"
        else:
            # For negative fault cases, any surviving frames of a flow must remain a strictly ordered subsequence
            for key, got_seq in actual_flow_order.items():
                exp_seq = oracle.dl_flow_order.get(key, [])
                it = iter(exp_seq)
                if not all(fid in it for fid in got_seq):
                    order_errs += 1
                    if not order_first_err:
                        order_first_err = f"Negative-case flow {key} reordered: got={got_seq} vs exp={exp_seq}"
        _add(
            "oracle_dl_per_flow_order",
            "strict per-flow wire FIFO",
            f"flows_checked={len(oracle.dl_flow_order)}, order_errs={order_errs}",
            order_errs == 0,
            order_first_err,
        )

    # 3. PUNT exact-byte verification (when scenario has expected punts or actual punts emitted)
    actual_punts = res.get("punt_packets") or []
    fw = res.get("fw_counters") or {}
    punt_drops = int(fw.get("fw_punt_ring_drops", 0))
    if oracle.punt_expected or actual_punts:
        punt_mismatch = 0
        punt_first_err = ""
        for p in actual_punts:
            fid = int(p["frame_id"])
            got = bytes.fromhex(p["pkt_hex"])
            exp = oracle.punt_expected.get(fid)
            if exp is None or got != exp.l3_bytes:
                punt_mismatch += 1
                if not punt_first_err:
                    punt_first_err = f"PUNT frame_id={fid} unexpected or byte mismatch"
        if not spec.is_negative:
            accounted = len(actual_punts) + punt_drops
            if accounted != len(oracle.punt_expected):
                punt_mismatch += 1
                if not punt_first_err:
                    punt_first_err = (
                        f"PUNT accounting mismatch: delivered={len(actual_punts)} + drops={punt_drops} "
                        f"!= expected={len(oracle.punt_expected)}"
                    )
        _add(
            "oracle_punt_exact_bytes",
            f"exact PUNT match (exp={len(oracle.punt_expected)})",
            f"delivered={len(actual_punts)}, drops={punt_drops}, mismatches={punt_mismatch}",
            punt_mismatch == 0,
            punt_first_err,
        )

    return gates


def compute_steady_cache_stats(res: dict[str, Any] | None, warmup_frac: float) -> dict[str, Any]:
    """Compute true SW cache hit rate & DMA1 fetches, optionally excluding warmup frames."""
    comps = (res or {}).get("frame_completions") or []
    if not comps:
        return {"steady_frames": 0, "steady_sw_hit_pct": 0.0, "steady_dma1_kicks": 0}
    start_idx = int(len(comps) * warmup_frac) if warmup_frac > 0.0 else 0
    sub = comps[start_idx:]
    hits = sum(1 for c in sub if c.get("action_code") in (ACT_UL_CACHE_HIT, ACT_DL_CACHE_HIT))
    dma_hits = sum(1 for c in sub if c.get("action_code") in (ACT_UL_DMA_HIT, ACT_DL_DMA_HIT))
    denom = hits + dma_hits
    kicks = sum(int(c.get("dma1_kicks", 0)) for c in sub)
    return {
        "steady_frames": len(sub),
        "steady_sw_hit_pct": round((hits / denom * 100.0) if denom > 0 else 0.0, 2),
        "steady_dma1_kicks": kicks,
    }


def compute_quartile_dl_p99(res: dict[str, Any] | None, oracle: ScenarioOracle) -> list[float]:
    """Compute Q1..Q4 time-segmented DL end-to-end P99 (us) aligned to VP epoch (same basis as dl_e2e_p99_us)."""
    if not res:
        return [0.0, 0.0, 0.0, 0.0]
    samples: list[tuple[float, float]] = []
    for tx in res.get("tx_completions", []):
        if int(tx.get("egress_port", 0)) & 0x80:
            continue
        t_done = float(tx.get("t_egress_done_us", 0.0))
        for fid in tx.get("frame_ids", []):
            arr = oracle.dl_arrival_us.get(int(fid))
            if arr is not None:
                samples.append((arr, t_done - arr))
    if len(samples) < 4:
        return [0.0, 0.0, 0.0, 0.0]
    # tx_completions.t_egress_done_us is absolute sim time (epoch_us + rel_us),
    # whereas dl_e2e_p99_us is relative to epoch_us. Since epoch_us is a constant
    # shift for all frames in a run, P99(t_done - arr) - dl_e2e_p99_us == epoch_us.
    all_raw = sorted(x[1] for x in samples)
    raw_p99 = all_raw[min(len(all_raw) - 1, int(0.99 * (len(all_raw) - 1)))]
    vp_p99 = float(res.get("dl_e2e_p99_us", 0.0))
    epoch_us = max(0.0, raw_p99 - vp_p99) if vp_p99 > 0.0 else 0.0
    samples.sort(key=lambda x: x[0])
    n = len(samples)
    out: list[float] = []
    for q in range(4):
        lo = (q * n) // 4
        hi = ((q + 1) * n) // 4
        lats = sorted(max(0.0, x[1] - epoch_us) for x in samples[lo:hi])
        idx = min(len(lats) - 1, int(0.99 * (len(lats) - 1)))
        out.append(round(lats[idx], 3))
    return out


# ---------------------------------------------------------------------------
# Scenario Builders
# ---------------------------------------------------------------------------

def _mk_std(
    tier: str,
    ports: list[int],
    *,
    agg_us: float = 125.0,
    n_flows: int = 32,
    dur_ms: float = 12.0,
    chip_profile: int = 1,
    dma2_mode: int = 2,
    static_rules: int = 16,
    seed: int = 20260983,
) -> dict[str, Any]:
    sc = generate_traffic_scenario(
        tier, ports, agg_window_us=agg_us, n_flows=n_flows, duration_ms=dur_ms,
        sdio_chip_profile=chip_profile, seed=seed,
    )
    sc["dma2_mode"] = dma2_mode
    sc["static_rules"] = make_static_rules(static_rules) if static_rules > 0 else []
    return sc


def _build_cache_same_set_conflict() -> dict[str, Any]:
    """8 DL flows whose entry_idx all map to SW cache set 0 (idx = 0, 64, 128, ..., 448)."""
    clients, _ = _make_flow_setup([DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], n_flows=2)
    flows = []
    for k in range(8):
        idx = k * 64  # all 8 flows map to set 0 (64-set x 4-way = 256-entry SW cache -> >4-way conflict!)
        c_idx = k % 2
        flows.append({
            "idx": idx,
            "client_idx": c_idx,
            "dst_port": clients[c_idx]["dst_port"],
            "proto": 1,  # TCP
            "lan_ip": clients[c_idx]["lan_ip"],
            "lan_port": 40000 + k,
            "remote_ip": int(ipaddress.IPv4Address(f"198.51.100.{10 + k}")),
            "remote_port": 8080 + k,
            "port_gen": 0,
            "client_gen": 1,
        })
    batches = []
    fid = 1000
    for b in range(20):
        pkts = [_make_dl_tcp(flows[k], f"SET0_B{b:02d}_F{k}".encode().ljust(200, b"X")).hex() for k in range(8)]
        batches.append({"batch_id": b, "arrival_us": 50.0 + b * 200.0, "first_frame_id": fid, "now_tick": b + 1, "l3_hex": pkts})
        fid += 8
    return _base_scenario(clients, flows, dl_batches=batches, dma2_mode=2)


def _build_bursty_miss_sweep() -> dict[str, Any]:
    """16 batches x 16 distinct cold-miss DL flows (256 total) to exercise cmdq_max_inflight=1..16."""
    clients, _ = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=4)
    flows = []
    for k in range(256):
        c_idx = k % 4
        flows.append({
            "idx": 100 + k,
            "client_idx": c_idx,
            "dst_port": clients[c_idx]["dst_port"],
            "proto": 1,  # TCP
            "lan_ip": clients[c_idx]["lan_ip"],
            "lan_port": 40000 + k,
            "remote_ip": int(ipaddress.IPv4Address(f"198.51.{100 + (k // 200)}.{10 + (k % 200)}")),
            "remote_port": 8080 + (k % 64),
            "port_gen": 0,
            "client_gen": 1,
        })
    batches = []
    fid = 2000
    for b in range(16):
        pkts = [
            _make_dl_tcp(flows[b * 16 + j], f"MISS_B{b:02d}_J{j:02d}".encode().ljust(240, b"M")).hex()
            for j in range(16)
        ]
        batches.append({"batch_id": b, "arrival_us": 20.0 + b * 150.0, "first_frame_id": fid, "now_tick": b + 1, "l3_hex": pkts})
        fid += 16
    return _base_scenario(clients, flows, dl_batches=batches, dma2_mode=2)


def _build_q1_scenario() -> dict[str, Any]:
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=6)
    f_b, f_c, f_a = flows[0], flows[1], flows[3]
    warm_b = _make_dl_tcp(f_b, b"WARM_USB_B" * 8)
    warm_c = _make_dl_tcp(f_c, b"WARM_SDIO_C" * 8)
    pkt_a = _make_dl_tcp(f_a, b"MISS_A_Q1_ENTRY__" * 8)
    pkt_b = _make_dl_tcp(f_b, b"HIT_B_USB_BYPASS_" * 8)
    pkt_c = _make_dl_tcp(f_c, b"HIT_C_SDIO_BYPASS" * 8)
    return _base_scenario(
        clients, flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": [warm_b.hex(), warm_c.hex()]},
            {"batch_id": 1, "arrival_us": 200.0, "first_frame_id": 102, "now_tick": 2, "l3_hex": [pkt_a.hex(), pkt_b.hex(), pkt_c.hex()]},
        ],
    )


def _build_mid_drain_ctrl_inv_order(inv_us: float = 136.0) -> dict[str, Any]:
    sc = generate_traffic_scenario("T2", [DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], 50.0, n_flows=2, duration_ms=1.0)
    sc.update(
        ul_aggregates=[], dl_batches=[], static_rules=[],
        sdio_init_credits=3, sdio_reserved_credits=2, sdio_cfm_us=1000.0, dma2_mode=1,
    )
    pkts = [_make_dl_tcp(sc["flows"][fi], bytes([40 + i]) * 257).hex() for i, fi in enumerate((0, 0, 0, 0, 0, 0, 1))]
    sc["dl_batches"] = [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": pkts}]
    sc["ctrl_events"] = [{"time_us": inv_us, "type": "full_cache_inv"}]
    return sc


def _build_mixed_usb_isolation() -> dict[str, Any]:
    sc = generate_traffic_scenario("T2", [DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], 50.0, n_flows=2, duration_ms=1.0)
    sc.update(
        ul_aggregates=[], dl_batches=[], static_rules=[],
        sdio_init_credits=3, sdio_reserved_credits=2, sdio_cfm_us=1000.0, dma2_mode=2,
    )
    pkts = [_make_dl_tcp(sc["flows"][fi], bytes([50 + i]) * 257).hex() for i, fi in enumerate((0, 0, 0, 0, 1))]
    sc["dl_batches"] = [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": pkts}]
    return sc


def _build_punt_slowpath(cap: int) -> dict[str, Any]:
    """Mixed fast-path USB+SDIO + TTL=1 PUNT flood with N45 1ms/pkt service."""
    sc = _mk_std("T2", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], agg_us=125.0, n_flows=16, dur_ms=12.0)
    sc["punt_ring_cap"] = cap
    sc["punt_n45_service_us"] = 1000.0
    # Inject DL TTL=1 punt packets interspersed into dl_batches
    f0 = sc["flows"][0]
    rem_ip = str(ipaddress.IPv4Address(f0["remote_ip"]))
    wan_port = encode_wan_port(f0["idx"], f0["port_gen"])
    punt_hex = tcp_packet(rem_ip, f0["remote_port"], WAN_IP_STR, wan_port, b"PUNT_TTL1" * 10, ttl=1, flags=0x10).hex()
    for idx, b in enumerate(sc["dl_batches"]):
        if idx % 3 == 0:
            b["l3_hex"].append(punt_hex)
            if "frame_arrivals_us" in b:
                b["frame_arrivals_us"].append(float(b["arrival_us"]))
    return sc


def _build_neg_dma2_err_isolation() -> dict[str, Any]:
    """Negative fault case: inject DMA2 AXI error on 3rd transfer, verify abort & Batch 2 recovery."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=4)
    b0 = [_make_dl_tcp(flows[0], b"B0_USB_" * 16).hex(), _make_dl_tcp(flows[1], b"B0_SDIO" * 16).hex()]
    b1 = [_make_dl_tcp(flows[2], b"B1_USB_" * 16).hex(), _make_dl_tcp(flows[3], b"B1_SDIO" * 16).hex()]
    b2 = [_make_dl_tcp(flows[0], b"B2_REC_U" * 16).hex(), _make_dl_tcp(flows[1], b"B2_REC_S" * 16).hex()]
    return _base_scenario(
        clients, flows,
        inject_dma2_err_nth=3,
        dma2_mode=2,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 200, "now_tick": 1, "l3_hex": b0},
            {"batch_id": 1, "arrival_us": 300.0, "first_frame_id": 202, "now_tick": 2, "l3_hex": b1},
            {"batch_id": 2, "arrival_us": 600.0, "first_frame_id": 204, "now_tick": 3, "l3_hex": b2},
        ],
    )


# ---------------------------------------------------------------------------
# Custom Validators
# ---------------------------------------------------------------------------

def _val_q1(require_sdio_wire: bool):
    def _v(
        res: dict[str, Any], profile: str, opt: str, _sc: dict[str, Any], _oracle: ScenarioOracle
    ) -> list[dict[str, Any]]:
        gates: list[dict[str, Any]] = []
        label = f"q1_{'80us' if require_sdio_wire else '40us'}_{profile}_{opt}"
        try:
            qt = _assert_q1_exact_timing(res, label, require_sdio_wire_before_rsp=require_sdio_wire)
            gates.append({
                "gate": "q1_exact_timing",
                "case_id": label,
                "profile": profile,
                "opt": opt,
                "threshold": "usb_b_wire<rsp_a & sdio_c_wire<rsp_a" if require_sdio_wire else "cpu/bus_start<rsp_a & usb_b_wire<rsp_a (sdio_c margin reported)",
                "measured": (
                    f"usb_b={qt['t_egress_done_b']:.2f}<rsp={qt['t_rsp_ready_a']:.2f}, "
                    f"sdio_c_bs={qt['t_bus_start_c']:.2f}, sdio_c_wire={qt['t_egress_done_c']:.2f} "
                    f"(margin={qt['sdio_c_margin_us']:+.2f}us)"
                ),
                "passed": True,
                "reason": "",
            })
        except AssertionError as exc:
            gates.append({
                "gate": "q1_exact_timing",
                "case_id": label,
                "profile": profile,
                "opt": opt,
                "threshold": "q1 exact contract",
                "measured": "AssertionError",
                "passed": False,
                "reason": str(exc),
            })
        return gates
    return _v


def _val_same_set_thrashing(
    res: dict[str, Any], profile: str, opt: str, _sc: dict[str, Any], _oracle: ScenarioOracle
) -> list[dict[str, Any]]:
    fwd = int(res.get("dl_fwd_frames", 0))
    steady = compute_steady_cache_stats(res, 0.25)
    ok = fwd == 160 and steady["steady_sw_hit_pct"] <= 55.0 and steady["steady_dma1_kicks"] >= 40
    return [{
        "gate": "same_set_conflict_thrashing",
        "case_id": "cache_same_set_conflict",
        "profile": profile,
        "opt": opt,
        "threshold": "dl_fwd==160 & steady_sw_hit_pct<=55% & steady_dma1_kicks>=40",
        "measured": f"dl_fwd={fwd}, steady_sw_hit_pct={steady['steady_sw_hit_pct']:.2f}%, steady_dma1_kicks={steady['steady_dma1_kicks']}",
        "passed": ok,
        "reason": "" if ok else f"Expected 160 forwarded set-0 conflict frames (<=55% hit, >=40 DMA1 kicks), got fwd={fwd}, hit={steady['steady_sw_hit_pct']}%, dma1={steady['steady_dma1_kicks']}",
    }]


def _val_tick0(
    res: dict[str, Any], profile: str, opt: str, _sc: dict[str, Any], _oracle: ScenarioOracle
) -> list[dict[str, Any]]:
    fw = res.get("fw_counters", {})
    ok = fw.get("fw_timer_irq_count", -1) == 0 and fw.get("fw_wfi_count", 0) >= 1
    return [{
        "gate": "tick0_pure_wfi_irq",
        "case_id": "micro_tick0_first_tail",
        "profile": profile,
        "opt": opt,
        "threshold": "timer_irq==0 & wfi>=1",
        "measured": f"timer_irq={fw.get('fw_timer_irq_count')}, wfi={fw.get('fw_wfi_count')}",
        "passed": ok,
        "reason": "" if ok else f"tick=0 WFI wakeup failed: {fw}",
    }]


def _val_mid_inv_order(
    res: dict[str, Any], profile: str, opt: str, _sc: dict[str, Any], _oracle: ScenarioOracle
) -> list[dict[str, Any]]:
    sdio_seq = [
        f.l3_bytes[-1]
        for tx in res.get("tx_completions", [])
        if tx.get("egress_port") == DP_PORT_WIFI_SDIO
        for f in decode_sdio_tx_adma_aggregate(bytes.fromhex(tx["wire_hex"])).frames
    ]
    usb_seq = [
        f.l3_bytes[-1]
        for tx in res.get("tx_completions", [])
        if tx.get("egress_port") == DP_PORT_USB_RNDIS
        for f in decode_rndis_rx_aggregate(bytes.fromhex(tx["wire_hex"])[: tx["valid_bytes"]]).frames
    ]
    ok = sdio_seq == [40, 41, 42, 43, 44, 45] and usb_seq == [46]
    return [{
        "gate": "same_flow_wire_order",
        "case_id": "micro_ctrl_inv_same_flow_order",
        "profile": profile,
        "opt": opt,
        "threshold": "sdio==[40..45] & usb==[46]",
        "measured": f"sdio={sdio_seq}, usb={usb_seq}",
        "passed": ok,
        "reason": "" if ok else f"Same-flow reordering detected: sdio={sdio_seq}, usb={usb_seq}",
    }]


def _val_neg_dma2_err(
    res: dict[str, Any], profile: str, opt: str, _sc: dict[str, Any], oracle: ScenarioOracle
) -> list[dict[str, Any]]:
    fw = res.get("fw_counters", {})
    err_cnt = int(fw.get("fw_dma_err_count", 0))
    acts = {c["frame_id"]: c["action_code"] for c in res.get("frame_completions", [])}
    rec_act_ok = acts.get(204) in (ACT_DL_CACHE_HIT, ACT_DL_DMA_HIT) and acts.get(205) in (ACT_DL_CACHE_HIT, ACT_DL_DMA_HIT)
    # Verify recovery batch frames 204 & 205 actually egressed with exact expected DNAT L3 bytes
    rec_bytes_ok = False
    rec_reason = ""
    try:
        decoded_by_fid = {fid: (port, l3) for port, fid, l3, _t in decode_all_dl_outputs(res)}
        b2_ok = True
        for fid in (204, 205):
            exp = oracle.dl_expected[fid]
            got = decoded_by_fid.get(fid)
            if got is None or got[0] != exp.port or got[1] != exp.l3_bytes:
                b2_ok = False
                rec_reason = f"Recovery frame {fid} missing or byte-corrupted"
                break
        rec_bytes_ok = b2_ok
    except Exception as exc:
        rec_reason = f"Wire decode error: {exc}"
    ok = bool(res.get("lifecycle_ok")) and err_cnt >= 1 and rec_act_ok and rec_bytes_ok
    return [{
        "gate": "neg_dma2_err_isolation_and_recovery",
        "case_id": "neg_dma2_err_isolation",
        "profile": profile,
        "opt": opt,
        "threshold": "lifecycle_ok & fw_dma_err>=1 & Batch2(204,205) exact-byte recovered",
        "measured": f"lifecycle={res.get('lifecycle_ok')}, fw_dma_err={err_cnt}, b2_act=({acts.get(204)},{acts.get(205)}), b2_bytes={rec_bytes_ok}",
        "passed": ok,
        "reason": "" if ok else (rec_reason or f"Fault isolation/recovery failed: err={err_cnt}, acts={acts}"),
    }]


def build_case_registry() -> list[CaseSpec]:
    mixed4 = [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO]
    mixed16 = [DP_PORT_USB_RNDIS if (i % 2 == 0) else DP_PORT_WIFI_SDIO for i in range(16)]
    return [
        # 1. Normal Load (T1-T4)
        CaseSpec(
            case_id="t1_delay_ack",
            group="normal_load",
            description="T1 delayed-ACK (220/110 Mbps, 4 clients, 16 flows, D40L, HW_SG, 12ms)",
            builder=lambda: _mk_std("T1", mixed4, agg_us=125.0, n_flows=16, dur_ms=12.0),
        ),
        CaseSpec(
            case_id="t1_per_pkt_ack",
            group="normal_load",
            description="T1 per-packet ACK (220/110 Mbps, 4 clients, 16 flows, D40L, HW_SG, 12ms)",
            builder=lambda: _mk_std("T1_ack1", mixed4, agg_us=125.0, n_flows=16, dur_ms=12.0),
        ),
        CaseSpec(
            case_id="t2_mixed_4u32f",
            group="normal_load",
            description="T2 4-client (2 USB + 2 SDIO) 32-flow mixed baseline, D40L, HW_SG, 12ms",
            builder=lambda: _mk_std("T2", mixed4, agg_us=50.0, n_flows=32, dur_ms=12.0),
            thresholds={"O2": {"min_egress_total_mbps": 150.0}, "Os": {"min_egress_total_mbps": 150.0}},
        ),
        CaseSpec(
            case_id="t3_mixed_16u128f",
            group="normal_load",
            description="T3 16-client 128-flow mixed load, D40L, HW_SG, 12ms",
            builder=lambda: _mk_std("T3", mixed16, agg_us=125.0, n_flows=128, dur_ms=12.0),
        ),
        CaseSpec(
            case_id="t4_297b_125us",
            group="normal_load",
            description="T4 297B peak load (4 SDIO, 16 flows, 125us, ASYNC, 6ms) — Suite 24 exact perf gate",
            builder=lambda: _mk_std("T4", [DP_PORT_WIFI_SDIO] * 4, agg_us=125.0, n_flows=16, dur_ms=6.0, dma2_mode=1, static_rules=0),
            thresholds={
                "natacc_cmdq_dw:O2": {"min_egress_total_mbps": 250.0},
                "natacc_cmdq_dw:Os": {"min_egress_total_mbps": 200.0},
            },
        ),
        CaseSpec(
            case_id="t4_256f_miss",
            group="normal_load",
            description="T4 256-flow high-miss stress (1 USB + 15 SDIO, 50us, HW_SG, 4ms) — Suite 24 exact perf gate",
            builder=lambda: _mk_std("T4", [DP_PORT_USB_RNDIS] + [DP_PORT_WIFI_SDIO] * 15, agg_us=50.0, n_flows=256, dur_ms=4.0, dma2_mode=2, static_rules=0),
            thresholds={
                "natacc_cmdq_dw:O2": {"min_egress_total_mbps": 120.0},
                "natacc_cmdq_dw:Os": {"min_egress_total_mbps": 100.0},
            },
        ),

        # 2. Topology & Chip Profile Corners
        CaseSpec(
            case_id="topo_pure_l3",
            group="topology",
            description="Topology: Pure L3 baseline (4 DTD clients, T2 32 flows, HW_SG, 12ms)",
            builder=lambda: _mk_std("T2", [DP_PORT_DTD] * 4, agg_us=125.0, n_flows=32, dur_ms=12.0),
        ),
        CaseSpec(
            case_id="topo_usb_only",
            group="topology",
            description="Topology: USB RNDIS only (4 USB clients, T2 32 flows, HW_SG, 12ms)",
            builder=lambda: _mk_std("T2", [DP_PORT_USB_RNDIS] * 4, agg_us=125.0, n_flows=32, dur_ms=12.0),
        ),
        CaseSpec(
            case_id="topo_sdio_d40l_only",
            group="topology",
            description="Topology: D40L SDIO only (4 SDIO clients, 50MB/s SDR50, T2 32 flows, 12ms)",
            builder=lambda: _mk_std("T2", [DP_PORT_WIFI_SDIO] * 4, agg_us=125.0, n_flows=32, dur_ms=12.0, chip_profile=1),
        ),
        CaseSpec(
            case_id="topo_dw_chip_25mbs",
            group="topology",
            description="Topology corner: Legacy DW Wi-Fi chip profile (25MB/s 50MHz, 2 USB + 2 SDIO, T2)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=12.0, chip_profile=0),
        ),

        # 3. DMA2 Modes Exact-Byte 3-Way Parity
        CaseSpec(
            case_id="dma2_sync_parity",
            group="dma2_modes",
            description="DMA2 Mode 0 (SYNC) exact-byte 3-way parity (T2 32 flows, 4ms)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=4.0, dma2_mode=0),
            check_exact_byte_parity=True,
        ),
        CaseSpec(
            case_id="dma2_async_parity",
            group="dma2_modes",
            description="DMA2 Mode 1 (ASYNC) exact-byte 3-way parity (T2 32 flows, 4ms)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=4.0, dma2_mode=1),
            check_exact_byte_parity=True,
        ),
        CaseSpec(
            case_id="dma2_hw_sg_parity",
            group="dma2_modes",
            description="DMA2 Mode 2 (HW_SG) exact-byte 3-way parity (T2 32 flows, 4ms)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=4.0, dma2_mode=2),
            check_exact_byte_parity=True,
        ),

        # 4. Cache & Concurrent Flow Scaling (excluding warmup from steady-state)
        CaseSpec(
            case_id="cache_cold_start",
            group="cache_scale",
            description="Cache cold start: 16 flows, 1ms burst (no warmup)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=50.0, n_flows=16, dur_ms=1.0),
            warmup_frac=0.0,
        ),
        CaseSpec(
            case_id="cache_warm_steady",
            group="cache_scale",
            description="Cache warmed steady-state: 16 flows, 12ms (first 25% warmup excluded from steady hit%)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=50.0, n_flows=16, dur_ms=12.0),
            warmup_frac=0.25,
        ),
        CaseSpec(
            case_id="cache_same_set_conflict",
            group="cache_scale",
            description="Cache same-set thrashing: 8 DL flows all hashing to set 0 (>4 ways)",
            builder=_build_cache_same_set_conflict,
            check_exact_byte_parity=True,
            warmup_frac=0.25,
            custom_validator=_val_same_set_thrashing,
        ),
        CaseSpec(
            case_id="cache_scale_64f",
            group="cache_scale",
            description="Flow scaling: 64 concurrent flows (T4, 10ms, >1300 frames, steady hit% excludes 25% warmup)",
            builder=lambda: _mk_std("T4", mixed4, agg_us=125.0, n_flows=64, dur_ms=10.0),
            warmup_frac=0.25,
        ),
        CaseSpec(
            case_id="cache_scale_128f",
            group="cache_scale",
            description="Flow scaling: 128 concurrent flows (T4, 10ms, >1300 frames, steady hit% excludes 25% warmup)",
            builder=lambda: _mk_std("T4", mixed4, agg_us=125.0, n_flows=128, dur_ms=10.0),
            warmup_frac=0.25,
        ),
        CaseSpec(
            case_id="cache_scale_256f",
            group="cache_scale",
            description="Flow scaling: 256 concurrent flows (T4, 10ms, >1300 frames, steady hit% excludes 25% warmup)",
            builder=lambda: _mk_std("T4", mixed4, agg_us=125.0, n_flows=256, dur_ms=10.0),
            warmup_frac=0.25,
        ),
        CaseSpec(
            case_id="cache_scale_512f",
            group="cache_scale",
            description="Flow scaling: 512 concurrent flows (T4, 10ms, >1300 frames, steady hit% excludes 25% warmup)",
            builder=lambda: _mk_std("T4", mixed4, agg_us=125.0, n_flows=512, dur_ms=10.0),
            warmup_frac=0.25,
        ),

        # 5. Micro-Timing & Ordering Contracts
        CaseSpec(
            case_id="micro_tick0_first_tail",
            group="micro_timing",
            description="tick=0 pure WFI/IRQ wakeup (first & tail batch, zero timer IRQs)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=16, dur_ms=4.0),
            tick_us=0.0,
            sim_us=30000.0,
            custom_validator=_val_tick0,
        ),
        CaseSpec(
            case_id="micro_q1_40us_boundary",
            group="micro_timing",
            description="Q1 40us boundary: CPU/bus_start overlap + USB B wire < RSP_READY (SDIO C margin reported)",
            builder=_build_q1_scenario,
            profiles=CMDQ_PROFILES,
            tick_us=0.0,
            sim_us=10000.0,
            cmdq_copy_delay_us=40.0,
            check_exact_byte_parity=True,
            custom_validator=_val_q1(require_sdio_wire=False),
        ),
        CaseSpec(
            case_id="micro_q1_80us_full_wire",
            group="micro_timing",
            description="Q1 80us full-wire overlap: BOTH USB B and SDIO C wire egress < A RSP_READY",
            builder=_build_q1_scenario,
            profiles=CMDQ_PROFILES,
            tick_us=0.0,
            sim_us=10000.0,
            cmdq_copy_delay_us=80.0,
            check_exact_byte_parity=True,
            custom_validator=_val_q1(require_sdio_wire=True),
        ),
        CaseSpec(
            case_id="micro_ctrl_inv_same_flow_order",
            group="micro_timing",
            description="Pass0 mid-drain full_cache_inv @136us same-flow SDIO wire order [40..45] + USB [46]",
            builder=lambda: _build_mid_drain_ctrl_inv_order(136.0),
            profiles=CMDQ_PROFILES,
            tick_us=0.0,
            sim_us=30000.0,
            cmdq_copy_delay_us=100.0,
            custom_validator=_val_mid_inv_order,
        ),
        CaseSpec(
            case_id="micro_mixed_usb_isolation",
            group="micro_timing",
            description="Original mixed 4-SDIO + 1-USB credit-exhaustion isolation (USB P99 < 100 us gate)",
            builder=_build_mixed_usb_isolation,
            tick_us=0.0,
            sim_us=30000.0,
            thresholds={"O2": {"max_dl_usb_e2e_p99_us": 100.0}, "Os": {"max_dl_usb_e2e_p99_us": 100.0}},
        ),

        # 6. Slow Path (PUNT cap 1 / 4 / 32, N45 1ms/pkt)
        CaseSpec(
            case_id="slow_punt_cap1",
            group="slow_path",
            description="Slow-path PUNT cap=1, N45=1ms/pkt, mixed fast-path isolation",
            builder=lambda: _build_punt_slowpath(1),
        ),
        CaseSpec(
            case_id="slow_punt_cap4",
            group="slow_path",
            description="Slow-path PUNT cap=4, N45=1ms/pkt, mixed fast-path isolation",
            builder=lambda: _build_punt_slowpath(4),
        ),
        CaseSpec(
            case_id="slow_punt_cap32",
            group="slow_path",
            description="Slow-path PUNT cap=32, N45=1ms/pkt, mixed fast-path isolation",
            builder=lambda: _build_punt_slowpath(32),
        ),

        # 7. Sustained Load (20ms / 100ms / 500ms + 100ms T4 256f overload tail-growth)
        CaseSpec(
            case_id="sustain_t2_20ms",
            group="sustained",
            description="Sustained T2 20ms short-window baseline (32 flows, D40L, HW_SG)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=20.0),
            sim_us=60000.0,
        ),
        CaseSpec(
            case_id="sustain_t2_100ms",
            group="sustained",
            description="Sustained T2 100ms medium-window stability (32 flows, D40L, HW_SG)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=100.0),
            sim_us=160000.0,
        ),
        CaseSpec(
            case_id="sustain_t2_500ms",
            group="sustained",
            description="Sustained T2 500ms long-window stability (32 flows, D40L, HW_SG)",
            builder=lambda: _mk_std("T2", mixed4, agg_us=125.0, n_flows=32, dur_ms=500.0),
            sim_us=600000.0,
        ),
        CaseSpec(
            case_id="sustain_t4_256f_100ms",
            group="sustained",
            description="Sustained T4 256-flow 100ms overload corner: offered vs egress rate & tail backlog",
            builder=lambda: _mk_std("T4", mixed4, agg_us=125.0, n_flows=256, dur_ms=100.0),
            sim_us=350000.0,
        ),

        # 8. Queue Resource Sweep (cmdq_max_inflight = 1 / 2 / 4 / 8 / 16)
        *[
            CaseSpec(
                case_id=f"res_inflight_{mi}",
                group="resource_sweep",
                description=f"CMDQ max_inflight={mi} sweep under 16x16 cold-miss burst (copy_delay=25us)",
                builder=_build_bursty_miss_sweep,
                profiles=CMDQ_PROFILES,
                sim_us=60000.0,
                cmdq_copy_delay_us=25.0,
                cmdq_max_inflight=mi,
            )
            for mi in (1, 2, 4, 8, 16)
        ],

        # 9. Negative Fault Isolation (explicit expected fault, never blindly ignored)
        CaseSpec(
            case_id="neg_dma2_err_isolation",
            group="negative_faults",
            description="Negative fault: DMA2 AXI error injection (nth=3), verify isolation, wire integrity & Batch 2 recovery",
            builder=_build_neg_dma2_err_isolation,
            profiles=CMDQ_PROFILES,
            tick_us=0.0,
            sim_us=10000.0,
            is_negative=True,
            expected_rc=0,
            check_3way_fwd_parity=False,
            custom_validator=_val_neg_dma2_err,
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
    # Remove any stale JSON before running so a failed run can never read old output
    if out_json.exists():
        out_json.unlink()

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
    if profile in CMDQ_PROFILES:
        cmd += [
            "--cmdq-copy-delay-us", str(cmdq_copy_delay_us),
            "--cmdq-max-inflight", str(cmdq_max_inflight),
        ]
    if trace_path is not None:
        cmd += ["--trace-out", str(trace_path)]

    t0 = time.perf_counter()
    # Run with cwd=out_json.parent so default u380_trace.json stays inside OUT/runs/ and never pollutes repo root
    cp = subprocess.run(cmd, cwd=out_json.parent, capture_output=True, text=True)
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
    oracle: ScenarioOracle | None = None,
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

    if oracle is None:
        oracle = build_scenario_oracle(sc)

    fw = res.get("fw_counters", {})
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
        exp_cmdq = 1 if profile in CMDQ_PROFILES else 0
        exp_dw = 1 if profile == "natacc_cmdq_dw" else 0
        _add(
            "backend_enable",
            f"cmdq={exp_cmdq},dw={exp_dw}",
            f"cmdq={fw.get('fw_cmdq_enabled')},dw={fw.get('fw_dw_enabled')}",
            fw.get("fw_cmdq_enabled") == exp_cmdq and fw.get("fw_dw_enabled") == exp_dw,
        )
        if exp_cmdq:
            _add("cmdq_inflight_zero", "== 0", fw.get("fw_cmdq_inflight"), fw.get("fw_cmdq_inflight") == 0)

    # Independent input-derived UL + DL (Pure L3 / USB / SDIO) + PUNT byte & per-flow order oracle
    gates.extend(
        verify_run_against_oracle(
            spec, res, oracle, profile, opt, sdio_chip_profile=int(sc.get("sdio_chip_profile", 1))
        )
    )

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
        gates.extend(spec.custom_validator(res, profile, opt, sc, oracle))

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
    oracle: ScenarioOracle,
    gates: list[dict[str, Any]],
) -> dict[str, Any]:
    offered = oracle.offered
    fw = (res or {}).get("fw_counters") or {}
    cmdq_hw = (res or {}).get("cmdq_hw") or {}
    dw_hw = (res or {}).get("dw_hw") or {}
    ph = (res or {}).get("phase_cycles_per_frame") or {}
    failed_gates = [g for g in gates if not g["passed"]]
    steady = compute_steady_cache_stats(res, spec.warmup_frac)
    q_p99 = compute_quartile_dl_p99(res, oracle)

    egress_span_us = float((res or {}).get("egress_span_us", 0.0))
    offered_span_us = float(offered["offered_span_us"])
    egress_to_offered_span_ratio = (
        round(egress_span_us / offered_span_us, 3) if offered_span_us > 1.0 and egress_span_us > 0.0 else 1.0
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
        "offered_ul_frames": offered["offered_ul_frames"],
        "offered_dl_frames": offered["offered_dl_frames"],
        "offered_total_frames": offered["offered_total_frames"],
        "offered_total_l3_bytes": offered["offered_total_l3_bytes"],
        "offered_total_mbps": round(offered["offered_total_mbps"], 3),
        "offered_span_us": round(offered_span_us, 1),
        "ul_fwd_frames": (res or {}).get("ul_fwd_frames", 0),
        "dl_fwd_frames": (res or {}).get("dl_fwd_frames", 0),
        "egress_total_mbps": round(float((res or {}).get("egress_total_mbps", 0.0)), 3),
        "egress_ul_mbps": round(float((res or {}).get("egress_ul_mbps", 0.0)), 3),
        "egress_dl_mbps": round(float((res or {}).get("egress_dl_mbps", 0.0)), 3),
        "egress_span_us": round(egress_span_us, 3),
        "egress_to_offered_span_ratio": egress_to_offered_span_ratio,
        "cfm_drain_span_us": round(float((res or {}).get("cfm_drain_span_us", 0.0)), 3),
        "cpu_util_pct": round(float((res or {}).get("cpu_util_pct", 0.0)), 2),
        "cpu_headroom_pct": round(float((res or {}).get("cpu_headroom_pct", 0.0)), 2),
        "dma_busy_pct": round(float((res or {}).get("dma_busy_pct", 0.0)), 2),
        "hyperram_busy_pct": round(float((res or {}).get("hyperram_busy_pct", 0.0)), 2),
        "usb_busy_pct": round(float((res or {}).get("usb_busy_pct", 0.0)), 2),
        "sdio_busy_pct": round(float((res or {}).get("sdio_busy_pct", 0.0)), 2),
        "steady_sw_hit_pct": steady["steady_sw_hit_pct"],
        "steady_dma1_kicks": steady["steady_dma1_kicks"],
        "ul_e2e_p99_us": round(float((res or {}).get("ul_e2e_p99_us", 0.0)), 3),
        "dl_e2e_p99_us": round(float((res or {}).get("dl_e2e_p99_us", 0.0)), 3),
        "dl_e2e_p99_q1_us": q_p99[0],
        "dl_e2e_p99_q2_us": q_p99[1],
        "dl_e2e_p99_q3_us": q_p99[2],
        "dl_e2e_p99_q4_us": q_p99[3],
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
        "cmdq_peak_inflight": cmdq_hw.get("peak_inflight", 0),
        "cmdq_rsp_credit_stalls": cmdq_hw.get("rsp_credit_stalls", 0),
        "cmdq_inflight_stalls": cmdq_hw.get("inflight_stalls", 0),
        "dw_xfers_done": dw_hw.get("xfers_done", 0),
        "dw_lli_fetched": dw_hw.get("lli_fetched", 0),
        "peak_dl_slots": (res or {}).get("peak_dl_slots", 0),
        "peak_ul_owners": (res or {}).get("peak_ul_owners", 0),
        "peak_sdio_inflight": (res or {}).get("peak_sdio_inflight_frames", 0),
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
        f"- **Coverage**: {meta['num_groups']} groups, {meta['num_cases']} unique cases, {meta['num_runs']} profile x opt runs",
        f"- **Per-Run Trace Saved**: `{meta['per_run_trace_saved']}`"
        + (" (per-run Perfetto traces written to runs/)" if meta["per_run_trace_saved"] else " (VP default u380_trace.json confined to runs/)"),
        "",
        "## Gate G7 ELF Budget Audit (64 KiB ILM / 64 KiB DLM)",
        "",
        "| Opt | ELF SHA256 (16B) | `.text` ILM (B) | ILM Span (B) | ILM Span Free (B) | DLM Static (B) | Stack Headroom (B) | Gate G7 |",
        "| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |",
    ]
    for opt, info in g7.items():
        lines.append(
            f"| `-{opt}` | `{info['elf_sha256'][:16]}` | {info['ilm_bytes']} | {info['ilm_span']} | "
            f"{info['ilm_free_bytes']} | {info['dlm_static_bytes']} | "
            f"{info['stack_headroom_bytes']} | {'PASS' if info['gate_g7_ok'] else 'FAIL'} |"
        )

    lines += [
        "",
        "## 3-Way Same-Traffic Summary",
        "",
        "| Case | Group | Opt | Profile | Egress Mbps | Offered Mbps | Egress/Offer Span | Headroom % | Cyc/Frm (NAT/DMA/Sched) | SW Hit% | DL P99 µs | USB P99 µs | SDIO P99 µs | Status |",
        "| --- | --- | --- | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | --- |",
    ]
    for r in rows:
        cyc_str = f"{r['cyc_total']:.0f} ({r['cyc_nat']:.0f}/{r['cyc_dma']:.0f}/{r['cyc_sched']:.0f})"
        status = "PASS" if r["passed"] else f"FAIL ({r['fail_reasons']})"
        lines.append(
            f"| `{r['case_id']}` | {r['group']} | `-{r['opt']}` | `{r['profile']}` | "
            f"{r['egress_total_mbps']:.2f} | {r['offered_total_mbps']:.1f} | {r['egress_to_offered_span_ratio']:.2f}x | "
            f"{r['cpu_headroom_pct']:.1f} | {cyc_str} | {r['steady_sw_hit_pct']:.1f} | "
            f"{r['dl_e2e_p99_us']:.1f} | {r['dl_usb_e2e_p99_us']:.1f} | {r['dl_sdio_e2e_p99_us']:.1f} | {status} |"
        )

    failed = [g for g in gates if not g["passed"]]
    lines += [
        "",
        f"## Gate Results ({len(gates) - len(failed)}/{len(gates)} PASS)",
        "",
    ]
    if not failed:
        lines.append("All configured independent-oracle, parity, and performance gates PASSED.")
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


def run_evaluator_self_tests() -> None:
    """Negative self-tests proving the evaluator rejects byte flips, drops, reordering, and bad recovery."""
    # Build a synthetic normal case (Pure L3 + UL) and synthetic negative case
    sc_norm = _build_q1_scenario()
    oracle_norm = build_scenario_oracle(sc_norm)
    spec_norm = CaseSpec(case_id="selftest_norm", group="selftest", description="selftest", builder=lambda: sc_norm)

    # Synthesize a valid Pure-L3-like response using exact oracle bytes
    def _make_good_dl_res(oracle: ScenarioOracle) -> dict[str, Any]:
        txs = []
        for fid in sorted(oracle.dl_expected):
            exp = oracle.dl_expected[fid]
            # Pad to 4B for Pure L3 test (override port to 0 for synthetic wire check)
            pad = (-len(exp.l3_bytes)) & 3
            txs.append({
                "req_id": fid,
                "egress_port": 0,
                "valid_bytes": len(exp.l3_bytes) + pad,
                "frame_ids": [fid],
                "t_egress_done_us": exp.arrival_us + 10.0,
                "wire_hex": (exp.l3_bytes + b"\x00" * pad).hex(),
            })
        return {
            "abi_ok": True,
            "sim_done": True,
            "lifecycle_ok": True,
            "ul_fwd_frames": 0,
            "dl_fwd_frames": len(oracle.dl_expected),
            "dtd_l3_hex": {},
            "tx_completions": txs,
            "punt_packets": [],
            "fw_counters": {"fw_cmdq_enabled": 1, "fw_dw_enabled": 0, "fw_cmdq_inflight": 0},
        }

    # Adjust oracle ports to 0 for synthetic Pure L3 check
    o_l3 = copy.deepcopy(oracle_norm)
    for exp in o_l3.dl_expected.values():
        exp.port = 0
    o_l3.dl_flow_order = {(0, k[1]): v for k, v in o_l3.dl_flow_order.items()}
    good_res = _make_good_dl_res(o_l3)
    assert all(g["passed"] for g in verify_run_against_oracle(spec_norm, good_res, o_l3, "natacc_cmdq", "O2")), (
        "Self-test baseline valid output failed oracle!"
    )

    # 1. Single-bit payload flip MUST FAIL
    bad_flip = copy.deepcopy(good_res)
    raw = bytearray.fromhex(bad_flip["tx_completions"][0]["wire_hex"])
    raw[len(o_l3.dl_expected[100].l3_bytes) - 1] ^= 1
    bad_flip["tx_completions"][0]["wire_hex"] = raw.hex()
    g_flip = verify_run_against_oracle(spec_norm, bad_flip, o_l3, "natacc_cmdq", "O2")
    assert any(not g["passed"] and g["gate"] == "oracle_dl_exact_bytes" for g in g_flip), (
        "Self-test failed: 1-bit payload flip was not rejected!"
    )

    # 2. Dropped frame MUST FAIL
    bad_drop = copy.deepcopy(good_res)
    bad_drop["tx_completions"].pop()
    bad_drop["dl_fwd_frames"] -= 1
    g_drop = verify_run_against_oracle(spec_norm, bad_drop, o_l3, "natacc_cmdq", "O2")
    assert any(not g["passed"] and g["gate"] == "oracle_dl_exact_bytes" for g in g_drop), (
        "Self-test failed: dropped frame was not rejected!"
    )

    # 3. Same-flow reordering (swap frame 100 and 103, both on flow 0) MUST FAIL
    bad_ooo = copy.deepcopy(good_res)
    txs = bad_ooo["tx_completions"]
    txs[0], txs[3] = txs[3], txs[0]
    g_ooo = verify_run_against_oracle(spec_norm, bad_ooo, o_l3, "natacc_cmdq", "O2")
    assert any(not g["passed"] and g["gate"] == "oracle_dl_per_flow_order" for g in g_ooo), (
        "Self-test failed: same-flow reordering was not rejected!"
    )

    # 4. Negative fault case with corrupted recovery frame 204 MUST FAIL
    sc_neg = _build_neg_dma2_err_isolation()
    o_neg = build_scenario_oracle(sc_neg)
    for exp in o_neg.dl_expected.values():
        exp.port = 0
    o_neg.dl_flow_order = {(0, k[1]): v for k, v in o_neg.dl_flow_order.items()}
    neg_res = _make_good_dl_res(o_neg)
    neg_res["fw_counters"]["fw_dma_err_count"] = 1
    neg_res["frame_completions"] = [
        {"frame_id": 204, "action_code": ACT_DL_CACHE_HIT},
        {"frame_id": 205, "action_code": ACT_DL_CACHE_HIT},
    ]
    # Corrupt frame 204 (index 4)
    raw204 = bytearray.fromhex(neg_res["tx_completions"][4]["wire_hex"])
    raw204[len(o_neg.dl_expected[204].l3_bytes) - 1] ^= 1
    neg_res["tx_completions"][4]["wire_hex"] = raw204.hex()
    g_neg = _val_neg_dma2_err(neg_res, "natacc_cmdq", "O2", sc_neg, o_neg)
    assert any(not g["passed"] for g in g_neg), (
        "Self-test failed: corrupted negative recovery batch was not rejected!"
    )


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
    parser.add_argument("--trace", action="store_true", help="Save per-run Perfetto trace JSON into runs/")
    parser.add_argument("--self-test", action="store_true", help="Run negative oracle/gate self-tests and exit")
    parser.add_argument("--list", action="store_true", help="List available cases and exit")
    args = parser.parse_args()

    if args.self_test:
        run_evaluator_self_tests()
        print("[Stage 3 Self-Test] PASS: payload flip, drop, same-flow OOO, and bad fault recovery all rejected.")
        return 0

    registry = build_case_registry()
    if args.list:
        for spec in registry:
            print(f"{spec.group:16s} {spec.case_id:32s} {spec.description}")
        return 0

    opts = [x.strip() for x in args.opts.split(",") if x.strip()]
    profiles = [x.strip() for x in args.profiles.split(",") if x.strip()]
    want_groups = {x.strip() for x in args.groups.split(",") if x.strip()}
    want_cases = {x.strip() for x in args.cases.split(",") if x.strip()}

    valid_groups = {s.group for s in registry}
    valid_cases = {s.case_id for s in registry}

    bad_opts = [o for o in opts if o not in ALL_OPTS]
    bad_profiles = [p for p in profiles if p not in ALL_PROFILES]
    bad_groups = sorted(want_groups - valid_groups)
    bad_cases = sorted(want_cases - valid_cases)
    if not opts or bad_opts:
        print(f"Invalid --opts: {bad_opts} (valid: {ALL_OPTS})", file=sys.stderr)
        return 2
    if not profiles or bad_profiles:
        print(f"Invalid --profiles: {bad_profiles} (valid: {ALL_PROFILES})", file=sys.stderr)
        return 2
    if bad_groups:
        print(f"Invalid --groups: {bad_groups} (valid: {sorted(valid_groups)})", file=sys.stderr)
        return 2
    if bad_cases:
        print(f"Invalid --cases: {bad_cases}", file=sys.stderr)
        return 2

    selected = [
        s for s in registry
        if (not want_groups or s.group in want_groups)
        and (not want_cases or s.case_id in want_cases)
    ]
    if not selected:
        print("No matching cases selected.", file=sys.stderr)
        return 2

    # Ensure at least one actual VP run will execute (never allow Gate G7 alone to pass an empty intersection)
    planned_runs = sum(
        len([p for p in profiles if p in s.profiles]) * len(opts)
        for s in selected
    )
    if planned_runs == 0:
        print(
            f"Zero VP runs match --profiles={profiles} and selected cases={[s.case_id for s in selected]}.",
            file=sys.stderr,
        )
        return 2

    # Always run fast evaluator self-tests before executing VP runs
    run_evaluator_self_tests()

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
        # Report conservative span-based ILM free bytes (ilm_limit - ilm_span) alongside .text ilm_bytes
        g7["ilm_text_free_bytes"] = int(g7["ilm_limit"]) - int(g7["ilm_bytes"])
        g7["ilm_free_bytes"] = int(g7["ilm_limit"]) - int(g7["ilm_span"])
        g7_audit[opt] = g7
        all_gates.append({
            "gate": "gate_g7_elf_budget",
            "case_id": "_global",
            "profile": "_all",
            "opt": opt,
            "threshold": "ILM_span<=65536B, DLM<=65536B, bounds_ok",
            "measured": (
                f"ILM_text={g7['ilm_bytes']}B, ILM_span={g7['ilm_span']}B "
                f"(span_free={g7['ilm_free_bytes']}B), stack_hdrm={g7['stack_headroom_bytes']}B"
            ),
            "passed": bool(g7["gate_g7_ok"]),
            "reason": "" if g7["gate_g7_ok"] else f"Gate G7 failed for -{opt}: {g7}",
        })

    rows: list[dict[str, Any]] = []

    for spec in selected:
        run_profiles = [p for p in profiles if p in spec.profiles]
        if not run_profiles:
            continue
        sc = spec.builder()
        sc_bytes = (json.dumps(sc, indent=2, sort_keys=True) + "\n").encode("utf-8")
        sc_sha = sha256_bytes(sc_bytes)
        sc_path = sc_dir / f"{spec.case_id}.json"
        sc_path.write_bytes(sc_bytes)
        oracle = build_scenario_oracle(sc)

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
                gates = evaluate_run_gates(spec, profile, opt, rc, res, sc, oracle=oracle)
                all_gates.extend(gates)
                row = extract_row(
                    spec, profile, opt, sc_sha, elf_hashes[opt], cmd, rc, wall_s, res, oracle, gates
                )
                rows.append(row)
                tag = "PASS" if row["passed"] else "FAIL"
                print(
                    f"[{tag}] {spec.case_id:30s} -{opt} {profile:15s} "
                    f"egress={row['egress_total_mbps']:6.2f} Mbps offer={row['offered_total_mbps']:6.1f} "
                    f"hr={row['cpu_headroom_pct']:5.1f}% dl_p99={row['dl_e2e_p99_us']:6.1f}us "
                    f"cyc={row['cyc_total']:6.1f} ({wall_s:.2f}s)",
                    flush=True,
                )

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
                    sdio_cp = int(sc.get("sdio_chip_profile", 1))
                    base_dl = Counter((port, l3) for port, _fid, l3, _t in decode_all_dl_outputs(base_r, sdio_chip_profile=sdio_cp))
                    base_ul = {k: v for k, v in (base_r.get("dtd_l3_hex") or {}).items()}
                    for p in run_profiles[1:]:
                        cur_r = per_opt_res[p]
                        assert cur_r is not None
                        cur_dl = Counter((port, l3) for port, _fid, l3, _t in decode_all_dl_outputs(cur_r, sdio_chip_profile=sdio_cp))
                        cur_ul = {k: v for k, v in (cur_r.get("dtd_l3_hex") or {}).items()}
                        ok_b = cur_dl == base_dl and cur_ul == base_ul
                        all_gates.append({
                            "gate": "3way_exact_ul_dl_byte_parity",
                            "case_id": spec.case_id,
                            "profile": f"{base_p} vs {p}",
                            "opt": opt,
                            "threshold": "exact decoded UL+DL L3 parity across profiles",
                            "measured": f"ul={len(cur_ul)}, dl={sum(cur_dl.values())}",
                            "passed": ok_b,
                            "reason": "" if ok_b else f"Decoded UL/DL L3 mismatch between {base_p} and {p}",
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
            "per_run_trace_saved": bool(args.trace),
            "num_groups": len({r["group"] for r in rows}),
            "num_cases": len({r["case_id"] for r in rows}),
            "num_runs": len(rows),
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
