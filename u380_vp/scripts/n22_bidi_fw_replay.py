"""V0.9.2 Patch 1 Real RV32EMAC N22 Full Bidirectional (UL + DL) C Firmware Replay & Pressure Matrix."""
import sys
from pathlib import Path as _Path

_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))

import argparse
import hashlib
import json
import re
import subprocess
import tempfile
from pathlib import Path

from build_vp import BUILD, ROOT, build, n22_toolchain
from bidi_replay import (
    WAN_IP,
    build_contention_scenario,
    build_smoke_scenario,
    encode_wan_port,
    eth_frame,
    expected_dnat,
    expected_snat,
    ip_u32,
    tcp_packet,
)
from traffic_models import (
    IngressFraming,
    build_flow_scale_scenario,
    build_imix_burst_scenario,
    build_static_rules,
    load_pcap_scenario,
    verify_pcap_and_pcapng_fidelity,
    write_synthetic_imix_pcap,
)


def compile_firmware(folder: Path, c_name: str, out_stem: str, opt: str = "-O2") -> Path:
    compiler, flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    elf = folder / f"{out_stem}_{opt.lstrip('-')}.elf"
    subprocess.run(
        [
            str(compiler),
            *flags,
            opt,
            "-ffreestanding",
            "-nostdlib",
            "-msmall-data-limit=0",
            "-mno-relax",
            "-mno-save-restore",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wstrict-aliasing=2",
            f"-I{inc_dir}",
            "-T",
            str(fw_dir / "n22_ul_fw.ld"),
            str(fw_dir / "n22_ul_start.S"),
            str(fw_dir / c_name),
            "-o",
            str(elf),
        ],
        check=True,
    )
    return elf


def compile_bidi_firmware(folder: Path, opt: str = "-O2") -> Path:
    return compile_firmware(folder, "n22_bidi_fw.c", "n22_bidi_fw", opt)


def verify_abi_mismatch_rejected(vp: Path, folder: Path, flows, static_rules, packets) -> None:
    """Negative test: loading an older UL-only ELF (fw_ready=0x52454144) with --bidi-replay
    MUST fail with ABI/capability mismatch and non-zero exit code."""
    ul_elf = compile_firmware(folder, "n22_ul_fw.c", "n22_ul_fw_neg", "-O2")
    in_path = folder / "bidi_fw_neg.in"
    with in_path.open("w", encoding="utf-8") as fh:
        fh.write(f"{ip_u32(WAN_IP)} {len(flows)} {len(static_rules)}\n")
        for idx, gen, lip, lp, rip, rp, proto in flows:
            fh.write(f"{idx} {gen} {ip_u32(lip)} {lp} {ip_u32(rip)} {rp} {proto}\n")
        for wp, lp, cidx, proto in static_rules:
            fh.write(f"{wp} {lp} {cidx} {proto}\n")
        for d, t_us, raw in packets:
            fh.write(f"{d} {t_us} {raw.hex()}\n")

    proc = subprocess.run(
        [
            str(vp),
            "--elf",
            str(ul_elf),
            "--profile",
            "natacc_target",
            "--bidi-replay",
            str(in_path),
            "--results-out",
            str(folder / "bidi_fw_neg.tsv"),
            "--trace-out",
            str(folder / "bidi_fw_neg_trace.json"),
            "--sim-us",
            "5000",
        ],
        cwd=folder,
        capture_output=True,
        text=True,
    )
    if proc.returncode == 0:
        raise RuntimeError("NEGATIVE TEST FAILED: UL-only ELF returned exit code 0 under --bidi-replay!")
    if "ABI/capability mismatch" not in proc.stderr:
        raise RuntimeError(
            f"NEGATIVE TEST FALSE-PASS: expected 'ABI/capability mismatch' in stderr, "
            f"got stdout={proc.stdout!r}, stderr={proc.stderr!r}"
        )
    print(f"PASS [Bidi ABI Handshake Negative Test] UL-only ELF rejected cleanly (rc={proc.returncode})")


def build_depth65_scenario():
    """66 UL + 10 DL = 76 packets at dtd_depth=65 so UL genuinely writes slot 64 (right below dl_pool_base)
    and wraps to slot 0 while DL concurrently uses dl_pool_base."""
    flows = []
    for i in range(16):
        flows.append((i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6))

    packets = []
    expected = []
    ul_sent = 0
    t_us = 0
    for k in range(76):
        idx, gen, lip, lp, rip, rp, _ = flows[k % 16]
        wp = encode_wan_port(idx, gen)
        if ul_sent < 66 and (k % 8 != 7):
            payload = f"UL{ul_sent:03d}".encode() + b"U" * 195
            l3 = tcp_packet(lip, lp, rip, rp, payload)
            packets.append(("U", t_us, eth_frame(l3)))
            expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
            ul_sent += 1
        else:
            payload = f"DL{k:03d}".encode() + b"D" * 195
            l3 = tcp_packet(rip, rp, WAN_IP, wp, payload)
            packets.append(("D", t_us, l3))
            expected.append(("D", None, expected_dnat(l3, lip, lp)))
        t_us += 2
    assert ul_sent == 66, f"Expected 66 UL packets to hit slot 64, got {ul_sent}"
    return flows, [], packets, expected


def build_ul_burst_dl_unblocked_scenario(ul_burst: int = 32):
    """P1-4 regression: 32 UL burst packets at t=0 (saturating the 8-slot UL ring under DTD=30us/depth=1)
    plus a DL packet arriving at t=1us. Independent UL/DL feeder threads must deliver DL immediately."""
    flows = [(i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6) for i in range(16)]
    packets = []
    expected = []
    for k in range(ul_burst):
        idx, gen, lip, lp, rip, rp, _ = flows[k % 16]
        wp = encode_wan_port(idx, gen)
        l3 = tcp_packet(lip, lp, rip, rp, f"UB{k:02d}".encode() + b"U" * 196)
        packets.append(("U", 0, eth_frame(l3)))
        expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
    idx, gen, lip, lp, rip, rp, _ = flows[0]
    wp = encode_wan_port(idx, gen)
    dl_l3 = tcp_packet(rip, rp, WAN_IP, wp, b"DL_PRIO" + b"D" * 193)
    packets.append(("D", 1, dl_l3))
    expected.append(("D", None, expected_dnat(dl_l3, lip, lp)))
    return flows, [], packets, expected


def build_punt_ttl_isolation_scenario(gap_us: int):
    """Patch 2 P1-5 regression: UL forward at t=0 followed by DL PUNT_TTL (TTL=1) at t=gap_us.
    Verifies previous packet's reap_pending_dma2() is charged to pend.pkt_idx, not to DL PUNT_TTL."""
    flows = [(0, 0, "192.168.1.10", 50000, "198.51.100.10", 443, 6)]
    idx, gen, lip, lp, rip, rp, _ = flows[0]
    wp = encode_wan_port(idx, gen)
    ul_l3 = tcp_packet(lip, lp, rip, rp, b"UL_FWD" + b"U" * 194)
    dl_ttl1 = tcp_packet(rip, rp, WAN_IP, wp, b"DL_TTL" + b"D" * 54, ttl=1)
    packets = [
        ("U", 0, eth_frame(ul_l3)),
        ("D", gap_us, dl_ttl1),
    ]
    expected = [
        ("U", "DMA_HIT", expected_snat(ul_l3, WAN_IP, wp)),
        ("D", "PUNT_TTL", b""),
    ]
    return flows, [], packets, expected


def build_redcap_330_sized(pkt_bytes: int = 297, total_packets: int = 480, static_rule_count: int = 0):
    """5G NR RedCap bidirectional peak: DL 220 Mbps + UL 110 Mbps = 330 Mbps (2:1 DL:UL, 16 flows)."""
    if pkt_bytes < 40:
        raise ValueError("pkt_bytes must be >= 40 (IPv4 20B + TCP 20B)")
    flows = []
    for i in range(16):
        flows.append((i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6))

    l3_payload = b"R" * (pkt_bytes - 40)
    us_per_pkt = (pkt_bytes * 8.0) / 330.0
    packets = []
    expected = []
    for k in range(total_packets):
        idx, gen, lip, lp, rip, rp, _ = flows[k % 16]
        wp = encode_wan_port(idx, gen)
        t_us = int(round(k * us_per_pkt))
        if (k % 3) == 0:
            l3 = tcp_packet(lip, lp, rip, rp, l3_payload)
            packets.append(("U", t_us, eth_frame(l3)))
            expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
        else:
            l3 = tcp_packet(rip, rp, WAN_IP, wp, l3_payload)
            packets.append(("D", t_us, l3))
            expected.append(("D", None, expected_dnat(l3, lip, lp)))
    static_rules = [(10001 + i, 8001 + i, i % 16, 6) for i in range(static_rule_count)]
    return flows, static_rules, packets, expected


def percentile(vals: list[float], q: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, int(q * (len(s) - 1)))
    return s[idx]


def p99(vals: list[float]) -> float:
    return percentile(vals, 0.99)


def size_bucket(nbytes: int) -> str:
    if nbytes <= 128:
        return "<=128B"
    if nbytes <= 512:
        return "129-512B"
    if nbytes <= 1024:
        return "513-1024B"
    return ">1024B"


def run_once(
    vp: Path,
    elf: Path,
    folder: Path,
    flows,
    static_rules,
    packets,
    expected,
    n22_mhz: float,
    dtd_us: float,
    dtd_depth: int,
    sim_us: float,
    tag: str,
    inject_dma2_err: int = -1,
    irq_mode: str = "poll",
    tick_us: float = 0.0,
    bg_cycles: int = 0,
) -> dict:
    in_path = folder / f"bidi_fw_{tag}.in"
    with in_path.open("w", encoding="utf-8") as fh:
        fh.write(f"{ip_u32(WAN_IP)} {len(flows)} {len(static_rules)}\n")
        for idx, gen, lip, lp, rip, rp, proto in flows:
            fh.write(f"{idx} {gen} {ip_u32(lip)} {lp} {ip_u32(rip)} {rp} {proto}\n")
        for wp, lp, cidx, proto in static_rules:
            fh.write(f"{wp} {lp} {cidx} {proto}\n")
        for d, t_us, raw in packets:
            fh.write(f"{d} {t_us} {raw.hex()}\n")

    res_path = folder / f"bidi_fw_packets_{tag}.tsv"
    trace_path = folder / f"u380_trace_{tag}.json"
    cmd = [
        str(vp),
        "--elf",
        str(elf),
        "--profile",
        "natacc_target",
        "--bidi-replay",
        str(in_path),
        "--results-out",
        str(res_path),
        "--trace-out",
        str(trace_path),
        "--n22-mhz",
        str(n22_mhz),
        "--dtd-us",
        str(dtd_us),
        "--dtd-depth",
        str(dtd_depth),
        "--sim-us",
        str(sim_us),
    ]
    if inject_dma2_err >= 0:
        cmd.extend(["--inject-dma2-err", str(inject_dma2_err)])
    if irq_mode != "poll":
        cmd.extend(["--irq-mode", irq_mode])
    if tick_us > 0.0:
        cmd.extend(["--tick-us", str(tick_us)])
    if bg_cycles > 0:
        cmd.extend(["--bg-cycles", str(bg_cycles)])

    proc = subprocess.run(cmd, check=True, cwd=folder, capture_output=True, text=True)

    m_summary = re.search(
        r"dtd_events=(\d+)\s+n45_events=(\d+)\s+dl_preemptions=(\d+)\s+"
        r"cpu_busy_us=([0-9.]+)\s+compute_us=([0-9.]+)\s+scheduler_us=([0-9.]+)\s+isr_us=([0-9.]+)\s+dma2_reap_us=([0-9.]+)\s+"
        r"dma_poll_us=([0-9.]+)\s+idle_us=([0-9.]+)\s+"
        r"span_us=([0-9.]+)\s+cpu_util_pct=([0-9.]+)\s+cpu_headroom_pct=([0-9.]+)\s+"
        r"dma2_pipelined=(\d+)\s+dma2_true_overlap_count=(\d+)\s+dma2_overlap_us=([0-9.]+)\s+dma2_overlap_pct=([0-9.]+)\s+"
        r"static_fast_rejects=(\d+)\s+static_mask_hits=(\d+)\s+"
        r"max_ul_ddr_slot=(0x[0-9a-fA-F]+)\s+min_dl_ddr_slot=(0x[0-9a-fA-F]+)\s+"
        r"wfi_count=(\d+)\s+ext_irq_count=(\d+)\s+timer_irq_count=(\d+)\s+fw_isr_cycles=(\d+)",
        proc.stdout,
    )
    if not m_summary:
        raise RuntimeError(f"Failed to parse VP++ Bidi FW summary line from stdout:\n{proc.stdout}")
    dtd_events = int(m_summary.group(1))
    n45_events = int(m_summary.group(2))
    dl_preemptions = int(m_summary.group(3))
    cpu_busy_us = float(m_summary.group(4))
    compute_us = float(m_summary.group(5))
    scheduler_us = float(m_summary.group(6))
    isr_us = float(m_summary.group(7))
    dma2_reap_us = float(m_summary.group(8))
    dma_poll_us = float(m_summary.group(9))
    idle_us = float(m_summary.group(10))
    span_us = float(m_summary.group(11))
    cpu_util_pct = float(m_summary.group(12))
    cpu_headroom_pct = float(m_summary.group(13))
    dma2_pipelined = int(m_summary.group(14))
    dma2_true_overlap_count = int(m_summary.group(15))
    dma2_overlap_us = float(m_summary.group(16))
    dma2_overlap_pct = float(m_summary.group(17))
    static_fast_rejects = int(m_summary.group(18))
    static_mask_hits = int(m_summary.group(19))
    max_ul_ddr_slot = int(m_summary.group(20), 16)
    min_dl_ddr_slot = int(m_summary.group(21), 16)
    wfi_count = int(m_summary.group(22))
    ext_irq_count = int(m_summary.group(23))
    timer_irq_count = int(m_summary.group(24))
    fw_isr_cycles = int(m_summary.group(25))

    raw_tsv = res_path.read_bytes()
    tsv_sha256 = hashlib.sha256(raw_tsv).hexdigest()
    lines = raw_tsv.decode("utf-8").splitlines()
    if len(lines) - 1 != len(expected):
        raise RuntimeError(f"Row count mismatch: {len(lines)-1} vs {len(expected)}")

    actions: dict[str, int] = {}
    by_action: dict[str, list[dict]] = {}
    by_size: dict[str, list[tuple[float, float]]] = {}
    dma1_kicks_total = 0
    ul_bytes = dl_bytes = 0
    ul_fwd_count = 0
    ul_lat: list[float] = []
    dl_lat: list[float] = []
    queue_vals: list[float] = []
    max_queue_us = 0.0
    ovf_hits = 0
    last_end = 0.0
    total_busy_cycles = 0.0

    for i, line in enumerate(lines[1:]):
        cols = line.split("\t")
        (
            d,
            arr,
            st,
            end,
            q_us,
            act,
            ovf,
            l3_hex,
            minstret,
            mcycle,
            dma1_k,
            ilm_f,
            dlm_c,
            mmio_c,
            poll_c,
            busy_u,
        ) = cols[:16]
        exp_d, exp_act, exp_l3 = expected[i]
        if d != exp_d:
            raise ValueError(f"Packet {i}: dir mismatch {d} != {exp_d}")
        if inject_dma2_err == i:
            if act != "DMA_ERR" or l3_hex != "":
                raise ValueError(f"Packet {i}: expected DMA_ERR with empty payload, got {act}")
        else:
            if exp_act is not None and act != exp_act:
                raise ValueError(f"Packet {i}: action mismatch {act} != {exp_act}")
            got_l3 = bytes.fromhex(l3_hex) if l3_hex else b""
            if got_l3 != exp_l3:
                raise ValueError(
                    f"Packet {i} ({d}/{act}): L3 byte mismatch (got {len(got_l3)} B vs exp {len(exp_l3)} B)"
                )
            if d == "U":
                ul_bytes += len(got_l3)
                if len(got_l3) > 0:
                    ul_fwd_count += 1
            else:
                dl_bytes += len(got_l3)

        actions[act] = actions.get(act, 0) + 1
        ovf_hits += int(ovf)
        q_val = float(q_us)
        queue_vals.append(q_val)
        max_queue_us = max(max_queue_us, q_val)
        lat = float(end) - float(arr)
        last_end = max(last_end, float(end))
        if d == "U":
            ul_lat.append(lat)
        else:
            dl_lat.append(lat)

        busy_f = float(busy_u)
        total_busy_cycles += busy_f * n22_mhz
        dma1_kicks_total += int(dma1_k)
        l3_len = len(bytes.fromhex(l3_hex)) if l3_hex else len(packets[i][2])
        by_size.setdefault(size_bucket(l3_len), []).append((busy_f * n22_mhz, lat))
        by_action.setdefault(act, []).append(
            {
                "minstret": int(minstret),
                "mcycle": int(mcycle),
                "dma1_kicks": int(dma1_k),
                "ilm_fetches": int(ilm_f),
                "dlm_cycles": float(dlm_c),
                "mmio_cycles": float(mmio_c),
                "dma_poll_cycles": float(poll_c),
                "cpu_busy_us": busy_f,
                "total_cycles": busy_f * n22_mhz,
            }
        )

    if dtd_events != ul_fwd_count or n45_events != ul_fwd_count:
        raise RuntimeError(
            f"DTD/N45 event count mismatch: dtd={dtd_events}, n45={n45_events}, expected_ul_fwd={ul_fwd_count}"
        )

    sum_pkt_busy_us = sum(x["cpu_busy_us"] for items in by_action.values() for x in items)
    if abs((sum_pkt_busy_us + scheduler_us + isr_us) - cpu_busy_us) > 0.05:
        raise RuntimeError(
            f"Timing conservation FAILED: sum_pkt_busy_us({sum_pkt_busy_us:.3f}) + "
            f"scheduler_us({scheduler_us:.3f}) + isr_us({isr_us:.3f}) != cpu_busy_us({cpu_busy_us:.3f})"
        )
    if abs((cpu_busy_us + idle_us) - span_us) > 0.05:
        raise RuntimeError(
            f"Window conservation FAILED: cpu_busy_us({cpu_busy_us:.3f}) + "
            f"idle_us({idle_us:.3f}) != span_us({span_us:.3f})"
        )

    tail_max_queue_us = max(queue_vals[-48:]) if queue_vals else 0.0

    action_stats = {}
    for act, items in sorted(by_action.items()):
        n = len(items)
        action_stats[act] = {
            "count": n,
            "mean_minstret": round(sum(x["minstret"] for x in items) / n, 1),
            "mean_mcycle": round(sum(x["mcycle"] for x in items) / n, 1),
            "mean_ilm_fetches": round(sum(x["ilm_fetches"] for x in items) / n, 1),
            "mean_dlm_cycles": round(sum(x["dlm_cycles"] for x in items) / n, 1),
            "mean_mmio_cycles": round(sum(x["mmio_cycles"] for x in items) / n, 1),
            "mean_dma_poll_cycles": round(sum(x["dma_poll_cycles"] for x in items) / n, 1),
            "mean_cpu_busy_us": round(sum(x["cpu_busy_us"] for x in items) / n, 3),
            "mean_total_cycles": round(sum(x["total_cycles"] for x in items) / n, 1),
        }

    dur_us = max(last_end, 1e-6)
    ul_mbps = (ul_bytes * 8.0) / dur_us
    dl_mbps = (dl_bytes * 8.0) / dur_us
    total_mbps = ul_mbps + dl_mbps

    return {
        "tag": tag,
        "packets": len(expected),
        "n22_mhz": n22_mhz,
        "dtd_us": dtd_us,
        "dtd_depth": dtd_depth,
        "actions": actions,
        "action_stats": action_stats,
        "overflow_hits": ovf_hits,
        "dtd_events": dtd_events,
        "n45_events": n45_events,
        "dl_preemptions": dl_preemptions,
        "ul_bytes": ul_bytes,
        "dl_bytes": dl_bytes,
        "duration_us": round(dur_us, 3),
        "ul_mbps": round(ul_mbps, 3),
        "dl_mbps": round(dl_mbps, 3),
        "total_mbps": round(total_mbps, 3),
        "ul_p99_us": round(p99(ul_lat), 3),
        "dl_p99_us": round(p99(dl_lat), 3),
        "max_queue_us": round(max_queue_us, 3),
        "tail_max_queue_us": round(tail_max_queue_us, 3),
        "cpu_busy_us": round(cpu_busy_us, 3),
        "sum_pkt_busy_us": round(sum_pkt_busy_us, 3),
        "scheduler_us": round(scheduler_us, 3),
        "isr_us": round(isr_us, 3),
        "dma2_reap_us": round(dma2_reap_us, 3),
        "compute_us": round(compute_us, 3),
        "dma_poll_us": round(dma_poll_us, 3),
        "idle_us": round(idle_us, 3),
        "span_us": round(span_us, 3),
        "cpu_util_pct": round(cpu_util_pct, 2),
        "cpu_headroom_pct": round(cpu_headroom_pct, 2),
        "dma2_pipelined": dma2_pipelined,
        "dma2_true_overlap_count": dma2_true_overlap_count,
        "dma2_overlap_us": round(dma2_overlap_us, 3),
        "dma2_overlap_pct": round(dma2_overlap_pct, 2),
        "static_fast_rejects": static_fast_rejects,
        "static_mask_hits": static_mask_hits,
        "max_ul_ddr_slot": f"0x{max_ul_ddr_slot:08x}",
        "min_dl_ddr_slot": f"0x{min_dl_ddr_slot:08x}",
        "p999_queue_us": round(percentile(queue_vals, 0.999), 3),
        "dma1_kicks_total": dma1_kicks_total,
        "dma1_kicks_per_pkt": round(dma1_kicks_total / max(len(expected), 1), 4),
        "sw_cache_hit_rate_pct": round(
            100.0
            * sum(actions.get(k, 0) for k in ("CACHE_HIT", "DL_CACHE_HIT", "OVERFLOW_CACHE_HIT"))
            / max(
                sum(
                    actions.get(k, 0)
                    for k in ("CACHE_HIT", "DL_CACHE_HIT", "OVERFLOW_CACHE_HIT", "DMA_HIT", "DL_DMA_HIT", "OVERFLOW_DMA_HIT")
                ),
                1,
            ),
            2,
        ),
        "size_buckets": {
            b: {
                "count": len(vs),
                "mean_cycles": round(sum(c for c, _ in vs) / len(vs), 1),
                "p99_lat_us": round(p99([l for _, l in vs]), 3),
            }
            for b, vs in sorted(by_size.items())
        },
        "irq_mode": irq_mode,
        "tick_us": tick_us,
        "bg_cycles": bg_cycles,
        "wfi_count": wfi_count,
        "ext_irq_count": ext_irq_count,
        "timer_irq_count": timer_irq_count,
        "fw_isr_cycles": fw_isr_cycles,
        "mean_total_cycles_per_pkt": round((cpu_busy_us * n22_mhz) / max(len(expected), 1), 1),
        "tsv_sha256": tsv_sha256,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--mode",
        choices=["smoke", "contention", "redcap330", "matrix", "static_sweep", "pcap", "imix", "flow_scale", "irq_eval"],
        default="smoke",
    )
    parser.add_argument("--pcap", type=Path, help="Input .pcap or .pcapng file for --mode pcap (synthetic IMIX PCAP used if omitted).")
    parser.add_argument("--lan-cidr", default="192.168.1.0/24")
    parser.add_argument("--target-mbps", type=float, default=330.0)
    parser.add_argument("--burst-size", type=int, default=16)
    parser.add_argument("--burst-every", type=int, default=64)
    parser.add_argument("--static-rules-collision", action="store_true", help="Craft 16 static rules colliding on 256-bit mask with DL flows.")
    parser.add_argument("--irq-mode", choices=["poll", "wfi", "irq"], default="poll")
    parser.add_argument("--tick-us", type=float, default=0.0)
    parser.add_argument("--bg-cycles", type=int, default=0)
    parser.add_argument("--static-rules", type=int, default=0)
    parser.add_argument("--pkt-bytes", type=int, default=297)
    parser.add_argument("--packets", type=int, default=480)
    parser.add_argument("--warmup-packets", type=int, default=0, help="Warmup packets before steady-state measurement in flow_scale mode.")
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--dtd-us", type=float, default=3.0)
    parser.add_argument("--dtd-depth", type=int, default=2)
    parser.add_argument("--sim-us", type=float, default=200000.0)
    parser.add_argument("--opt", choices=["O2", "Os"], default="O2")
    parser.add_argument("--check-dma-err", action="store_true")
    parser.add_argument("--check-negative", action="store_true")
    parser.add_argument(
        "--no-assert-sustains",
        action="store_true",
        help="Do not fail redcap330 mode when throughput or queueing thresholds are violated (exploratory runs only).",
    )
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if args.mode == "flow_scale" and (args.warmup_packets < 0 or args.packets <= 0):
        parser.error("flow_scale requires --warmup-packets >= 0 and --packets > 0")

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix=f"n22-bidi-fw-{args.mode}-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    print(f"Run directory: {folder}", flush=True)

    elf = compile_bidi_firmware(folder, f"-{args.opt}")
    vp = args.vp.resolve() if args.vp else build(with_vpp=True)

    if args.mode == "smoke":
        flows, static_rules, packets, expected = build_smoke_scenario()
        if args.check_negative:
            verify_abi_mismatch_rejected(vp, folder, flows, static_rules, packets)
        report = run_once(
            vp, elf, folder, flows, static_rules, packets, expected,
            args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us, f"smoke_{args.opt}"
        )
        if args.check_dma_err:
            err_rep = run_once(
                vp, elf, folder, flows, static_rules, packets, expected,
                args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us, f"smoke_dma_err_{args.opt}",
                inject_dma2_err=0,
            )
            report["dma2_err_recovery"] = {"passed": True, "actions": err_rep["actions"]}
            print("PASS [Bidi FW Fault Injection] DMA2 AXI_ERR on UL pkt 0 recovered cleanly!")
        (folder / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(json.dumps(report, indent=2))
        print(f"PASS [N22 Bidi FW smoke/{args.opt}] {report['packets']} packets verified byte-for-byte!")
        return 0

    if args.mode == "contention":
        flows, static_rules, packets, expected = build_contention_scenario(total_packets=120)
        r_fast = run_once(vp, elf, folder, flows, static_rules, packets, expected,
                          args.n22_mhz, 3.0, 2, args.sim_us, "dtd3_d2")
        r_slow = run_once(vp, elf, folder, flows, static_rules, packets, expected,
                          args.n22_mhz, 15.0, 1, args.sim_us, "dtd15_d1")
        d65_flows, d65_rules, d65_pkts, d65_exp = build_depth65_scenario()
        r_deep = run_once(vp, elf, folder, d65_flows, d65_rules, d65_pkts, d65_exp,
                          args.n22_mhz, 3.0, 65, args.sim_us, "dtd3_d65_slot64")
        if r_fast["tsv_sha256"] == r_slow["tsv_sha256"]:
            raise RuntimeError("Contention check FAILED: DTD=3us/depth=2 produced identical TSV to DTD=15us/depth=1!")
        if r_slow["dl_preemptions"] == 0 or r_slow["max_queue_us"] <= 0.0:
            raise RuntimeError(f"Contention check FAILED: expected DL preemption & queueing under DTD=15us/d1, got {r_slow}")
        if r_deep["dtd_events"] != 66 or r_deep["n45_events"] != 66:
            raise RuntimeError(f"Depth-65 check FAILED: expected 66 UL events (reaching slot 64), got {r_deep}")
        if r_deep["max_ul_ddr_slot"] != "0x40120000" or r_deep["min_dl_ddr_slot"] != "0x40120800":
            raise RuntimeError(
                f"Depth-65 address boundary check FAILED: expected UL slot64=0x40120000 / DL slot0=0x40120800, "
                f"got UL={r_deep['max_ul_ddr_slot']} DL={r_deep['min_dl_ddr_slot']}"
            )
        b_flows, b_rules, b_pkts, b_exp = build_ul_burst_dl_unblocked_scenario(32)
        r_burst = run_once(vp, elf, folder, b_flows, b_rules, b_pkts, b_exp,
                           args.n22_mhz, 30.0, 1, args.sim_us, "ul_burst32_dl_unblocked")
        if r_burst["dl_p99_us"] >= 30.0 or r_burst["dl_preemptions"] == 0:
            raise RuntimeError(
                f"UL-burst DL-unblocked check FAILED: DL was blocked by full UL ring "
                f"(dl_p99_us={r_burst['dl_p99_us']}, dl_preemptions={r_burst['dl_preemptions']})"
            )
        t0_flows, t0_rules, t0_pkts, t0_exp = build_punt_ttl_isolation_scenario(0)
        r_ttl0 = run_once(vp, elf, folder, t0_flows, t0_rules, t0_pkts, t0_exp,
                          args.n22_mhz, 3.0, 2, args.sim_us, "punt_ttl_gap0")
        t50_flows, t50_rules, t50_pkts, t50_exp = build_punt_ttl_isolation_scenario(50)
        r_ttl50 = run_once(vp, elf, folder, t50_flows, t50_rules, t50_pkts, t50_exp,
                           args.n22_mhz, 3.0, 2, args.sim_us, "punt_ttl_gap50")
        s0 = r_ttl0["action_stats"]["PUNT_TTL"]
        s50 = r_ttl50["action_stats"]["PUNT_TTL"]
        if s0["mean_dma_poll_cycles"] != 0.0 or s50["mean_dma_poll_cycles"] != 0.0:
            raise RuntimeError(f"PUNT_TTL DMA-poll leak FAILED: gap0={s0}, gap50={s50}")
        if abs(s0["mean_cpu_busy_us"] - s50["mean_cpu_busy_us"]) > 0.05:
            raise RuntimeError(f"PUNT_TTL reap isolation FAILED: gap0={s0}, gap50={s50}")

        out = {
            "dtd3_d2": r_fast,
            "dtd15_d1": r_slow,
            "dtd3_d65_slot64": r_deep,
            "ul_burst32_dl_unblocked": r_burst,
            "punt_ttl_gap0": r_ttl0,
            "punt_ttl_gap50": r_ttl50,
        }
        (folder / "report.json").write_text(json.dumps(out, indent=2), encoding="utf-8")
        print(json.dumps(out, indent=2))
        print(
            f"PASS [N22 Bidi FW contention/{args.opt}] dtd15_d1 max_queue={r_slow['max_queue_us']}us "
            f"dl_preemptions={r_slow['dl_preemptions']} d65_slot64={r_deep['max_ul_ddr_slot']}/{r_deep['min_dl_ddr_slot']} "
            f"ul_burst32_dl_p99={r_burst['dl_p99_us']}us punt_ttl_gap0/50={s0['mean_cpu_busy_us']}/{s50['mean_cpu_busy_us']}us "
            f"dma2_ovlp={r_fast['dma2_true_overlap_count']}/{r_fast['dma2_pipelined']}({r_fast['dma2_overlap_pct']}%)!"
        )
        return 0

    if args.mode == "redcap330":
        flows, static_rules, packets, expected = build_redcap_330_sized(args.pkt_bytes, args.packets, args.static_rules)
        report = run_once(
            vp, elf, folder, flows, static_rules, packets, expected,
            args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
            f"redcap330_{args.pkt_bytes}B_{int(args.n22_mhz)}MHz_{args.opt}",
            irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
        )
        target_pps = 330e6 / (args.pkt_bytes * 8.0)
        budget_cyc = (args.n22_mhz * 1e6) / target_pps
        sustains = bool(
            report["total_mbps"] >= 325.0
            and report["cpu_util_pct"] < 98.0
            and report["max_queue_us"] < 200.0
            and report["tail_max_queue_us"] < 50.0
        )
        report["pkt_bytes"] = args.pkt_bytes
        report["target_pps"] = round(target_pps, 1)
        report["budget_cycles_per_pkt"] = round(budget_cyc, 1)
        report["sustains_330mbps"] = sustains
        (folder / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(json.dumps(report, indent=2))
        if not args.no_assert_sustains and not sustains:
            raise RuntimeError(
                f"FAIL [N22 Bidi FW redcap330/{args.opt}] performance SLA violated: "
                f"total={report['total_mbps']:.2f} Mbps (<325), util={report['cpu_util_pct']:.1f}% (>=98), "
                f"maxQ={report['max_queue_us']:.1f}us (>=200), tailQ={report['tail_max_queue_us']:.1f}us (>=50)"
            )
        status_tag = "PASS" if sustains else "INFO (SATURATED / --no-assert-sustains)"
        print(
            f"{status_tag} [N22 Bidi FW redcap330/{args.opt}] {args.pkt_bytes}B @ {args.n22_mhz:.0f}MHz: "
            f"total={report['total_mbps']:.2f} Mbps (UL={report['ul_mbps']:.2f}, DL={report['dl_mbps']:.2f}), "
            f"cpu_util={report['cpu_util_pct']:.1f}%, headroom={report['cpu_headroom_pct']:.1f}%, "
            f"maxQ={report['max_queue_us']:.1f}us, tailQ={report['tail_max_queue_us']:.1f}us, "
            f"cycles/pkt={report['mean_total_cycles_per_pkt']:.1f}/{budget_cyc:.1f}"
        )
        return 0

    if args.mode == "static_sweep":
        results = []
        for s_cnt in (0, 1, 4, 8, 16):
            flows, static_rules, packets, expected = build_redcap_330_sized(args.pkt_bytes, args.packets, s_cnt)
            rep = run_once(
                vp, elf, folder, flows, static_rules, packets, expected,
                args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
                f"static{s_cnt}_{args.pkt_bytes}B_{int(args.n22_mhz)}MHz_{args.opt}",
            )
            rep["static_rules"] = s_cnt
            results.append(rep)
            print(
                f"  [static={s_cnt:2d} | {args.pkt_bytes}B @ {args.n22_mhz:.0f}MHz {args.opt}] "
                f"out={rep['total_mbps']:6.2f} Mbps | cyc/pkt={rep['mean_total_cycles_per_pkt']:6.1f} | "
                f"util={rep['cpu_util_pct']:5.1f}% headroom={rep['cpu_headroom_pct']:5.1f}% | "
                f"dma2_pipe={rep['dma2_pipelined']} fast_rej={rep['static_fast_rejects']} mask_hit={rep['static_mask_hits']}",
                flush=True,
            )
        (folder / "static_sweep.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        return 0

    if args.mode == "pcap":
        fidelity = verify_pcap_and_pcapng_fidelity(folder)
        is_synthetic = args.pcap is None
        pcap_path = args.pcap.resolve() if args.pcap else write_synthetic_imix_pcap(folder / "synthetic_imix.pcap", total_packets=args.packets)
        flows, static_rules, packets, expected, meta = load_pcap_scenario(
            pcap_path,
            lan_cidr=args.lan_cidr,
            target_mbps=args.target_mbps if args.target_mbps > 0 else None,
            max_packets=args.packets if args.pcap else None,
            static_rule_count=args.static_rules,
            framing=IngressFraming("eth_raw"),
        )
        rep = run_once(
            vp, elf, folder, flows, static_rules, packets, expected,
            args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
            f"pcap_{args.opt}",
            irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
        )
        meta["is_synthetic"] = is_synthetic
        rep["pcap_meta"] = meta
        rep["pcap_fidelity_check"] = fidelity
        (folder / "pcap_report.json").write_text(json.dumps(rep, indent=2), encoding="utf-8")
        print(json.dumps(rep, indent=2))
        print(
            f"PASS [N22 Bidi FW pcap/{args.opt}] {rep['packets']} pkts ({meta['flows']} flows, mean={meta['mean_l3_bytes']}B): "
            f"out={rep['total_mbps']:.2f} Mbps, cyc/pkt={rep['mean_total_cycles_per_pkt']:.1f}, "
            f"headroom={rep['cpu_headroom_pct']:.1f}%, sw_hit={rep['sw_cache_hit_rate_pct']:.1f}%, "
            f"maxQ={rep['max_queue_us']:.1f}us"
        )
        return 0

    if args.mode == "imix":
        flows, static_rules, packets, expected, meta = build_imix_burst_scenario(
            total_packets=args.packets,
            target_mbps=args.target_mbps,
            burst_size=args.burst_size,
            burst_every=args.burst_every,
            static_rule_count=args.static_rules,
            static_collision=args.static_rules_collision,
            framing=IngressFraming("eth_raw"),
        )
        rep = run_once(
            vp, elf, folder, flows, static_rules, packets, expected,
            args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
            f"imix_{args.opt}",
            irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
        )
        rep["imix_meta"] = meta
        (folder / "imix_report.json").write_text(json.dumps(rep, indent=2), encoding="utf-8")
        print(json.dumps(rep, indent=2))
        print(
            f"PASS [N22 Bidi FW imix/{args.opt}] {rep['packets']} pkts (mean={meta['mean_l3_bytes']}B, burst={args.burst_size}/{args.burst_every}, "
            f"collision={args.static_rules_collision}): out={rep['total_mbps']:.2f} Mbps, "
            f"cyc/pkt={rep['mean_total_cycles_per_pkt']:.1f}, headroom={rep['cpu_headroom_pct']:.1f}%, "
            f"sw_hit={rep['sw_cache_hit_rate_pct']:.1f}%, maxQ={rep['max_queue_us']:.1f}us, p999Q={rep['p999_queue_us']:.1f}us"
        )
        return 0

    if args.mode == "flow_scale":
        print(f"Full run: {args.warmup_packets} warmup + {args.packets} measured packets. "
              "Only steady_* metrics exclude warmup.")
        results = []
        flow_counts = (16, 64, 256, 512, 1024)
        for dist in ("zipf", "uniform"):
            for nf in flow_counts:
                tag = f"fscale_{dist}_{nf}_{args.opt}"
                flows, static_rules, packets, expected, meta = build_flow_scale_scenario(
                    num_flows=nf,
                    total_packets=args.packets,
                    warmup_packets=args.warmup_packets,
                    pkt_bytes=args.pkt_bytes,
                    target_mbps=args.target_mbps,
                    distribution=dist,
                    static_rule_count=args.static_rules,
                )
                rep = run_once(
                    vp, elf, folder, flows, static_rules, packets, expected,
                    args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
                    tag,
                )
                tsv_lines = (folder / f"bidi_fw_packets_{tag}.tsv").read_text(encoding="utf-8").splitlines()[1:]
                steady_rows = tsv_lines[args.warmup_packets :]
                st_hit = 0
                st_tot = 0
                st_dma1 = 0
                for line in steady_rows:
                    cols = line.split("\t")
                    act = cols[5]
                    if act in ("CACHE_HIT", "DL_CACHE_HIT", "OVERFLOW_CACHE_HIT"):
                        st_hit += 1
                        st_tot += 1
                    elif act in ("DMA_HIT", "DL_DMA_HIT", "OVERFLOW_DMA_HIT"):
                        st_tot += 1
                    st_dma1 += int(cols[10])
                rep["steady_sw_cache_hit_rate_pct"] = round(100.0 * st_hit / max(st_tot, 1), 2)
                rep["steady_dma1_kicks_per_pkt"] = round(st_dma1 / max(len(steady_rows), 1), 4)
                rep["flow_meta"] = meta
                results.append(rep)
                print(
                    f"  [flows={nf:4d} {dist:<7s} touched={meta['unique_flows_touched']:4d}/{nf:<4d}] "
                    f"steady_touched={meta['unique_flows_touched_steady']:4d} | "
                    f"out={rep['total_mbps']:6.2f} Mbps | steady_sw_hit={rep['steady_sw_cache_hit_rate_pct']:5.1f}% | "
                    f"steady_dma1/pkt={rep['steady_dma1_kicks_per_pkt']:.3f} | cyc/pkt={rep['mean_total_cycles_per_pkt']:6.1f} | "
                    f"headroom={rep['cpu_headroom_pct']:5.1f}% | maxQ={rep['max_queue_us']:6.1f}us",
                    flush=True,
                )
        (folder / "flow_scale_report.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"PASS [N22 Bidi FW flow_scale/{args.opt}] {len(results)} points saved -> {folder / 'flow_scale_report.json'}")
        return 0

    if args.mode == "irq_eval":
        flows, static_rules, packets, expected = build_redcap_330_sized(args.pkt_bytes, args.packets, args.static_rules)
        cases = [
            ("poll", "poll", 0.0, 0),
            ("wfi", "wfi", 0.0, 0),
            ("irq_notick", "irq", 0.0, 0),
            ("irq_1ms_bg0", "irq", 1000.0, 0),
            ("irq_1ms_bg2k", "irq", 1000.0, 2000),
            ("irq_1ms_bg10k", "irq", 1000.0, 10000),
        ]
        results = []
        for label, imode, tus, bgc in cases:
            rep = run_once(
                vp, elf, folder, flows, static_rules, packets, expected,
                args.n22_mhz, args.dtd_us, args.dtd_depth, args.sim_us,
                f"irq_{label}_{args.opt}",
                irq_mode=imode, tick_us=tus, bg_cycles=bgc,
            )
            rep["case"] = label
            results.append(rep)
            print(
                f"  [{label:<14s}] out={rep['total_mbps']:6.2f} Mbps | cyc/pkt={rep['mean_total_cycles_per_pkt']:6.1f} | "
                f"headroom={rep['cpu_headroom_pct']:5.1f}% | isr_us={rep['isr_us']:6.2f} | "
                f"wfi={rep['wfi_count']:4d} ext_irq={rep['ext_irq_count']:4d} tmr_irq={rep['timer_irq_count']:2d} | "
                f"maxQ={rep['max_queue_us']:6.1f}us",
                flush=True,
            )
        # Verify WFI actually slept and IRQ mode actually executed both external and timer ISRs
        if results[1]["wfi_count"] == 0:
            raise RuntimeError("IRQ eval FAILED: wfi mode recorded wfi_count == 0")
        if results[4]["ext_irq_count"] == 0 or results[4]["timer_irq_count"] == 0 or results[4]["isr_us"] <= 0.0:
            raise RuntimeError(f"IRQ eval FAILED: irq_1ms_bg2k did not observe expected ISRs: {results[4]}")
        # P1-4 Verification: per-packet minstret/mcycle must NOT absorb timer-ISR background cycles
        tsv_bg2k = (folder / f"bidi_fw_packets_irq_irq_1ms_bg2k_{args.opt}.tsv").read_text(encoding="utf-8").splitlines()[1:]
        tsv_bg10k = (folder / f"bidi_fw_packets_irq_irq_1ms_bg10k_{args.opt}.tsv").read_text(encoding="utf-8").splitlines()[1:]
        max_ins_diff = 0
        max_cyc_diff = 0
        compared = 0
        for r2, r10 in zip(tsv_bg2k, tsv_bg10k):
            c2, c10 = r2.split("\t"), r10.split("\t")
            if c2[5] == c10[5] and c2[5] in ("CACHE_HIT", "DL_CACHE_HIT") and c2[11] == c10[11]:
                max_ins_diff = max(max_ins_diff, abs(int(c10[8]) - int(c2[8])))
                max_cyc_diff = max(max_cyc_diff, abs(int(c10[9]) - int(c2[9])))
                compared += 1
        if compared == 0:
            raise RuntimeError("P1-4 ISR attribution FAILED: no matching CACHE_HIT packets to compare")
        if max_ins_diff or max_cyc_diff:
            raise RuntimeError(
                f"P1-4 ISR attribution FAILED: bg2k vs bg10k CACHE_HIT packet counters diverged "
                f"(max_ins_diff={max_ins_diff}, max_cyc_diff={max_cyc_diff}, expected 0)"
            )
        results[5]["bg2k_vs_bg10k_compared_packets"] = compared
        results[5]["bg2k_vs_bg10k_max_pkt_ins_diff"] = max_ins_diff
        results[5]["bg2k_vs_bg10k_max_pkt_cyc_diff"] = max_cyc_diff
        (folder / "irq_eval_report.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"PASS [N22 Bidi FW irq_eval/{args.opt}] 6 scheduling/IRQ modes verified -> {folder / 'irq_eval_report.json'}")
        return 0

    # mode == "matrix": 5 packet sizes x 3 frequencies at 330 Mbps
    sizes = [64, 128, 297, 512, 1460]
    freqs = [200.0, 225.0, 250.0]
    results = []
    for sz in sizes:
        flows, static_rules, packets, expected = build_redcap_330_sized(sz, args.packets, args.static_rules)
        target_pps = 330e6 / (sz * 8.0)
        for mhz in freqs:
            rep = run_once(
                vp, elf, folder, flows, static_rules, packets, expected,
                mhz, args.dtd_us, args.dtd_depth, args.sim_us,
                f"mat_{sz}B_{int(mhz)}MHz_{args.opt}",
            )
            budget_cyc = (mhz * 1e6) / target_pps
            rep["pkt_bytes"] = sz
            rep["static_rules"] = args.static_rules
            rep["target_pps"] = round(target_pps, 1)
            rep["budget_cycles_per_pkt"] = round(budget_cyc, 1)
            rep["sustains_330mbps"] = bool(
                rep["total_mbps"] >= 325.0
                and rep["cpu_util_pct"] < 98.0
                and rep["max_queue_us"] < 200.0
                and rep["tail_max_queue_us"] < 50.0
            )
            results.append(rep)
            print(
                f"  [{sz:4d}B @ {mhz:3.0f}MHz s={args.static_rules:2d}] out={rep['total_mbps']:6.2f} Mbps "
                f"(UL={rep['ul_mbps']:6.2f} DL={rep['dl_mbps']:6.2f}) | "
                f"cyc/pkt={rep['mean_total_cycles_per_pkt']:6.1f}/{budget_cyc:6.1f} | "
                f"util={rep['cpu_util_pct']:5.1f}% headroom={rep['cpu_headroom_pct']:5.1f}% | "
                f"maxQ={rep['max_queue_us']:7.1f}us | {'PASS' if rep['sustains_330mbps'] else 'SATURATED'}",
                flush=True,
            )

    (folder / "matrix_report.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\nMatrix saved to {folder / 'matrix_report.json'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
