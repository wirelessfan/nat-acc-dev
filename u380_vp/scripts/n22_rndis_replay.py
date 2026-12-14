"""V0.9.5.1 Real RV32EMAC N22 RNDIS Aggregate Replay, uni_netbuf Type-B Lifecycle & Batch/IRQ Eval."""
from __future__ import annotations

import argparse
import ipaddress
import json
import subprocess
import sys
import tempfile
from pathlib import Path

_U380_ROOT = Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))

from bidi_replay import (  # noqa: E402
    WAN_IP,
    encode_wan_port,
    eth_frame,
    expected_dnat,
    expected_snat,
    tcp_packet,
)
from build_vp import BUILD, build, rv32_compiler  # noqa: E402
from rndis_models import (  # noqa: E402
    build_golden_297_64_frames,
    pack_rndis_rx_aggregate,
    pack_rndis_tx_sg_aggregate,
    verify_rndis_golden_vectors,
)

WAN_IP_U32 = int(ipaddress.IPv4Address(WAN_IP))
GW_MAC = bytes.fromhex("020000000001")
LAN_MAC_0 = bytes.fromhex("020000000010")


def ip_u32(s: str) -> int:
    return int(ipaddress.IPv4Address(s))


def build_rndis_fw(out_dir: Path, opt: str = "O2") -> Path:
    gcc = rv32_compiler()
    if not gcc:
        raise RuntimeError("RISC-V cross compiler not found")
    elf = out_dir / f"n22_rndis_fw_{opt}.elf"
    cmd = [
        gcc,
        "-march=rv32emac_zicsr_zifencei",
        "-mabi=ilp32e",
        f"-{opt}",
        "-ffreestanding",
        "-nostdlib",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wstrict-aliasing=2",
        f"-I{_U380_ROOT / 'include'}",
        "-T",
        str(_U380_ROOT / "firmware" / "n22_ul_fw.ld"),
        str(_U380_ROOT / "firmware" / "n22_ul_start.S"),
        str(_U380_ROOT / "firmware" / "n22_rndis_fw.c"),
        "-o",
        str(elf),
    ]
    subprocess.run(cmd, check=True)
    return elf


def run_vp_rndis(
    vp_bin: Path,
    elf: Path,
    scenario: dict,
    run_dir: Path,
    tag: str,
    *,
    n22_mhz: float = 200.0,
    sim_us: float = 100000.0,
    irq_mode: str = "poll",
    tick_us: float = 0.0,
    bg_cycles: int = 0,
) -> dict:
    sc_path = run_dir / f"{tag}_scenario.json"
    out_path = run_dir / f"{tag}_out.json"
    trace_path = run_dir / f"{tag}_trace.json"
    sc_path.write_text(json.dumps(scenario))

    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", "natacc_target",
        "--n22-mhz", str(n22_mhz),
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--tick-us", str(tick_us),
        "--bg-cycles", str(bg_cycles),
        "--rndis-replay", str(sc_path),
        "--rndis-out", str(out_path),
        "--trace-out", str(trace_path),
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"VP++ RNDIS replay [{tag}] failed (rc={proc.returncode}):\n{proc.stdout}\n{proc.stderr}"
        )
    res = json.loads(out_path.read_text())

    # Assert 5-phase + ISR time conservation
    ph = res["phase_us"]
    ph_sum = ph["unwrap_us"] + ph["nat_us"] + ph["encap_us"] + ph["dma_us"] + ph["sched_us"] + ph["isr_us"]
    diff = abs(ph_sum - res["cpu_busy_us"])
    assert diff <= 0.05, f"[{tag}] Phase time conservation violated: sum={ph_sum:.4f} vs busy={res['cpu_busy_us']:.4f}"
    assert res["abi_ok"] and res["sim_done"] and not res["owner_err"]
    assert res["fw_counters"]["ref_underflows"] == 0
    assert res["fw_counters"]["free_owners_end"] == 8
    return res


def make_static_rules(count: int) -> list[dict]:
    rules = []
    for i in range(count):
        rules.append({
            "wan_port": 8080 + i * 17,
            "lan_port": 8080 + i * 17,
            "proto": 1,
            "client_idx": 0,
            "flags": 1,
        })
    return rules


def run_golden_mode(vp_bin: Path, elf: Path, run_dir: Path, opt: str) -> dict:
    # 1. Python independent golden vector & edge-case verification
    py_golden = verify_rndis_golden_vectors()

    # 2. Build golden 297 B + 64 B frames & flow setup
    ips, eths = build_golden_297_64_frames()
    flow_idx = 7
    wan_port = encode_wan_port(flow_idx, 1)
    exp_ul_snat = [expected_snat(ip, WAN_IP, wan_port) for ip in ips]

    # Build 6 UL RNDIS RX aggregates covering:
    #   agg 0: 478 B RX golden vector (pad outside M0, 4 B step) -> 2 frames SNAT
    #   agg 1: 482 B TX SG golden vector (pad inside M0, 8 B align) -> 2 frames SNAT
    #   agg 2: DataOffset=40 (legal 4 B gap) -> 2 frames SNAT
    #   agg 3: PPI non-zero on frame 1 -> frame 0 SNAT, frame 1 PUNT_RNDIS_EXT
    #   agg 4: Truncated tail on frame 1 -> frame 0 SNAT, err_offset=356
    #   agg 5: DataOffset=0 (illegal) -> 0 frames, err_offset=0
    rx_478 = pack_rndis_rx_aggregate(eths, pad_in_msg_len=False, align=4).wire_bytes
    tx_482 = pack_rndis_tx_sg_aggregate(eths, usb_zlp_term=True).wire_bytes
    gap_40 = pack_rndis_rx_aggregate(eths, data_offset=40, pad_in_msg_len=False, align=4).wire_bytes
    ppi_agg = pack_rndis_rx_aggregate(eths, per_frame_overrides={1: {"ppi_offset": 36, "ppi_len": 4}}).wire_bytes
    trunc_agg = rx_478[:-5]
    bad_off = bytearray(rx_478)
    bad_off[8:12] = (0).to_bytes(4, "little")

    ul_aggs = [
        {"batch_id": 0, "arrival_us": 10.0,  "first_frame_id": 0,  "expected_frames": 2, "now_tick": 1, "wire_hex": rx_478.hex()},
        {"batch_id": 1, "arrival_us": 60.0,  "first_frame_id": 2,  "expected_frames": 2, "now_tick": 1, "wire_hex": tx_482.hex()},
        {"batch_id": 2, "arrival_us": 110.0, "first_frame_id": 4,  "expected_frames": 2, "now_tick": 1, "wire_hex": gap_40.hex()},
        {"batch_id": 3, "arrival_us": 160.0, "first_frame_id": 6,  "expected_frames": 2, "now_tick": 1, "wire_hex": ppi_agg.hex()},
        {"batch_id": 4, "arrival_us": 210.0, "first_frame_id": 8,  "expected_frames": 1, "now_tick": 1, "wire_hex": trunc_agg.hex()},
        {"batch_id": 5, "arrival_us": 260.0, "first_frame_id": 9,  "expected_frames": 0, "now_tick": 1, "wire_hex": bytes(bad_off).hex()},
    ]

    # Build 2 DL batches covering:
    #   dl batch 0: 297 B + 64 B -> DNAT -> 482 B RNDIS TX SG aggregate (8 B align, pad in M0, 0 trailing pad)
    #   dl batch 1: 454 B L3 -> 44 + 14 + 454 = 512 B -> +1 B USB termination = 513 B!
    dl_ip0 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port, b"\x00" * 257)
    dl_ip1 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port, b"\x00" * 24)
    dl_ip512 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port, b"\x00" * 414)
    assert len(dl_ip0) == 297 and len(dl_ip1) == 64 and len(dl_ip512) == 454

    exp_dl_dnat0 = expected_dnat(dl_ip0, "192.168.1.10", 50000)
    exp_dl_dnat1 = expected_dnat(dl_ip1, "192.168.1.10", 50000)
    exp_dl_dnat512 = expected_dnat(dl_ip512, "192.168.1.10", 50000)

    def make_dl_eth(l3: bytes) -> bytes:
        return LAN_MAC_0 + GW_MAC + b"\x08\x00" + l3

    exp_tx_batch0 = pack_rndis_tx_sg_aggregate([make_dl_eth(exp_dl_dnat0), make_dl_eth(exp_dl_dnat1)], usb_zlp_term=True)
    exp_tx_batch1 = pack_rndis_tx_sg_aggregate([make_dl_eth(exp_dl_dnat512)], usb_zlp_term=True)
    assert len(exp_tx_batch0.wire_bytes) == 482
    assert len(exp_tx_batch1.wire_bytes) == 513 and exp_tx_batch1.usb_term_bytes == 1

    dl_batches = [
        {"batch_id": 0, "arrival_us": 300.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": [dl_ip0.hex(), dl_ip1.hex()]},
        {"batch_id": 1, "arrival_us": 360.0, "first_frame_id": 102, "now_tick": 1, "l3_hex": [dl_ip512.hex()]},
    ]

    scenario = {
        "wan_ip": WAN_IP_U32,
        "dtd_depth": 4,
        "dtd_us": 3.0,
        "usb_term_policy": 1,
        "clients": [
            {"idx": 0, "lan_ip": ip_u32("192.168.1.10"), "lan_mac": LAN_MAC_0.hex(), "client_gen": 1, "flags": 1, "dst_port": 1}
        ],
        "static_rules": make_static_rules(16),
        "flows": [
            {
                "idx": flow_idx, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 1,
                "lan_ip": ip_u32("192.168.1.10"), "remote_ip": ip_u32("198.51.100.10"),
                "lan_port": 50000, "remote_port": 443,
            }
        ],
        "ul_aggregates": ul_aggs,
        "dl_batches": dl_batches,
    }

    res = run_vp_rndis(vp_bin, elf, scenario, run_dir, f"golden_{opt}")

    # Byte-for-byte verification of all UL SNAT'd L3 packets read by DTD
    dtd = res["dtd_l3_hex"]
    for fid, exp_l3 in [
        (0, exp_ul_snat[0]), (1, exp_ul_snat[1]),  # 478 B RX golden
        (2, exp_ul_snat[0]), (3, exp_ul_snat[1]),  # 482 B TX SG golden
        (4, exp_ul_snat[0]), (5, exp_ul_snat[1]),  # DataOffset=40
        (6, exp_ul_snat[0]),                       # PPI agg frame 0
        (8, exp_ul_snat[0]),                       # Truncated tail frame 0
    ]:
        got = bytes.fromhex(dtd[str(fid)])
        assert got == exp_l3, f"UL DTD L3 mismatch on frame {fid}: got {len(got)} B vs exp {len(exp_l3)} B"

    # Verify PPI frame 7 was punted (RND1_ACT_PUNT_RNDIS_EXT = 17) and not sent to DTD
    assert "7" not in dtd
    fcomp = {c["frame_id"]: c for c in res["frame_completions"]}
    assert fcomp[7]["action_code"] == 17

    # Verify owner release records (frames_parsed & err_offset)
    rels = res["owner_releases"]
    assert len(rels) == 6
    assert rels[0]["frames_parsed"] == 2 and rels[0]["err_offset"] == 0xFFFFFFFF
    assert rels[1]["frames_parsed"] == 2 and rels[1]["err_offset"] == 0xFFFFFFFF
    assert rels[2]["frames_parsed"] == 2 and rels[2]["err_offset"] == 0xFFFFFFFF
    assert rels[3]["frames_parsed"] == 2 and rels[3]["err_offset"] == 0xFFFFFFFF
    assert rels[4]["frames_parsed"] == 1 and rels[4]["err_offset"] == 356
    assert rels[5]["frames_parsed"] == 0 and rels[5]["err_offset"] == 0

    # Byte-for-byte verification of DL RNDIS TX SG aggregates (482 B & 513 B)
    txc = res["tx_completions"]
    assert len(txc) == 2
    assert bytes.fromhex(txc[0]["wire_hex"]) == exp_tx_batch0.wire_bytes, "DL 482 B TX SG wire mismatch!"
    assert txc[0]["total_bytes"] == 482 and txc[0]["usb_term_bytes"] == 0
    assert bytes.fromhex(txc[1]["wire_hex"]) == exp_tx_batch1.wire_bytes, "DL 513 B USB-term TX SG wire mismatch!"
    assert txc[1]["total_bytes"] == 513 and txc[1]["usb_term_bytes"] == 1

    print(
        f"PASS [V0.9.5.1 Golden/{opt}] 478B RX + 482B TX-SG + DataOffset=40/0 + Trunc + PPI + "
        f"DL 482B & 513B(USB-term) byte-verified! owners_rel=6/6 free_owners=8/8"
    )
    return {"py_golden": py_golden, "vp_golden": res}


def run_backpressure_mode(vp_bin: Path, elf: Path, run_dir: Path, opt: str) -> dict:
    """Stage C: 16-frame RNDIS aggregate under dtd_depth=2, dtd_us=15us, concurrent DL preemption & DMA2 err."""
    flow_idx = 12
    wan_port = encode_wan_port(flow_idx, 2)
    ip_297 = tcp_packet("192.168.1.10", 51000, "198.51.100.10", 443, b"\x00" * 257)
    eth_311 = eth_frame(ip_297)
    agg_16 = pack_rndis_rx_aggregate([eth_311] * 16, pad_in_msg_len=False, align=4).wire_bytes
    exp_snat = expected_snat(ip_297, WAN_IP, wan_port)

    dl_ip = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port, b"\x00" * 257)
    exp_dnat = expected_dnat(dl_ip, "192.168.1.10", 51000)
    exp_dl_tx = pack_rndis_tx_sg_aggregate([LAN_MAC_0 + GW_MAC + b"\x08\x00" + exp_dnat] * 4, usb_zlp_term=True)

    scenario = {
        "wan_ip": WAN_IP_U32,
        "dtd_depth": 2,
        "dtd_us": 15.0,
        "usb_term_policy": 1,
        "inject_dma2_err_frame": 5,  # Inject DMA2 AXI_ERR on frame 5 of the 16-frame aggregate
        "clients": [
            {"idx": 0, "lan_ip": ip_u32("192.168.1.10"), "lan_mac": LAN_MAC_0.hex(), "client_gen": 1, "flags": 1, "dst_port": 1}
        ],
        "static_rules": make_static_rules(16),
        "flows": [
            {
                "idx": flow_idx, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 2,
                "lan_ip": ip_u32("192.168.1.10"), "remote_ip": ip_u32("198.51.100.10"),
                "lan_port": 51000, "remote_port": 443,
            }
        ],
        "ul_aggregates": [
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 16, "now_tick": 1, "wire_hex": agg_16.hex()}
        ],
        "dl_batches": [
            {"batch_id": 0, "arrival_us": 30.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": [dl_ip.hex()] * 4},
            {"batch_id": 1, "arrival_us": 80.0, "first_frame_id": 104, "now_tick": 1, "l3_hex": [dl_ip.hex()] * 4},
        ],
    }

    res = run_vp_rndis(vp_bin, elf, scenario, run_dir, f"backpressure_{opt}", irq_mode="irq")
    fw = res["fw_counters"]
    assert fw["dma_err_count"] == 1
    assert fw["dl_preemptions"] >= 1, f"Expected DL preemption under DTD stall, got {fw['dl_preemptions']}"
    assert fw["dtd_submitted"] == 15 and fw["dtd_retired"] == 15
    assert "5" not in res["dtd_l3_hex"]
    for fid in range(16):
        if fid == 5:
            continue
        assert bytes.fromhex(res["dtd_l3_hex"][str(fid)]) == exp_snat
    for txc in res["tx_completions"]:
        assert bytes.fromhex(txc["wire_hex"]) == exp_dl_tx.wire_bytes

    print(
        f"PASS [V0.9.5.1 Backpressure/{opt}] 16-frame agg in dtd_depth=2: "
        f"dl_preemptions={fw['dl_preemptions']}, dma_err=1 recovered, 15 UL + 8 DL byte-verified, free_owners=8/8"
    )
    return res


def build_330mbps_rndis_scenario(
    total_packets: int,
    batch_size: int,
    *,
    pkt_bytes: int = 297,
    flows: int = 16,
    static_rules: int = 16,
    coalesce_dtd_irq: bool = True,
) -> dict:
    """Build 5G NR RedCap 330 Mbps (UL 110 + DL 220 Mbps) RNDIS aggregate scenario."""
    # 1:2 UL:DL ratio, total_packets divisible by 3*batch_size
    ul_total = (total_packets // 3 // batch_size) * batch_size
    dl_total = ul_total * 2
    payload_len = pkt_bytes - 40
    assert payload_len >= 0

    flow_list = []
    ul_eth_by_flow = []
    dl_l3_by_flow = []
    for f in range(flows):
        fidx = f + 1
        lport = 40000 + f
        rport = 443 + f
        wport = encode_wan_port(fidx, 1)
        flow_list.append({
            "idx": fidx, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 1,
            "lan_ip": ip_u32("192.168.1.10"), "remote_ip": ip_u32("198.51.100.10"),
            "lan_port": lport, "remote_port": rport,
        })
        ul_ip = tcp_packet("192.168.1.10", lport, "198.51.100.10", rport, b"\x00" * payload_len)
        dl_ip = tcp_packet("198.51.100.10", rport, WAN_IP, wport, b"\x00" * payload_len)
        ul_eth_by_flow.append(eth_frame(ul_ip))
        dl_l3_by_flow.append(dl_ip)

    # Exact inter-packet spacing for UL 110 Mbps & DL 220 Mbps at pkt_bytes L3
    ul_gap_us = (pkt_bytes * 8.0) / 110.0  # 21.6 us for 297 B
    dl_gap_us = (pkt_bytes * 8.0) / 220.0  # 10.8 us for 297 B

    ul_aggs = []
    fid = 0
    for b in range(ul_total // batch_size):
        frames = [ul_eth_by_flow[(b * batch_size + k) % flows] for k in range(batch_size)]
        wire = pack_rndis_rx_aggregate(frames, pad_in_msg_len=False, align=4).wire_bytes
        ul_aggs.append({
            "batch_id": b,
            "arrival_us": round(10.0 + (b + 1) * batch_size * ul_gap_us, 3),
            "first_frame_id": fid,
            "expected_frames": batch_size,
            "now_tick": 1 + b,
            "wire_hex": wire.hex(),
        })
        fid += batch_size

    dl_batches = []
    for b in range(dl_total // batch_size):
        l3s = [dl_l3_by_flow[(b * batch_size + k) % flows].hex() for k in range(batch_size)]
        dl_batches.append({
            "batch_id": b,
            "arrival_us": round(10.0 + (b + 1) * batch_size * dl_gap_us, 3),
            "first_frame_id": fid,
            "now_tick": 1 + b,
            "l3_hex": l3s,
        })
        fid += batch_size

    return {
        "wan_ip": WAN_IP_U32,
        "dtd_depth": max(4, batch_size),
        "dtd_us": 3.0,
        "usb_term_policy": 1,
        "coalesce_dtd_irq": coalesce_dtd_irq,
        "clients": [
            {"idx": 0, "lan_ip": ip_u32("192.168.1.10"), "lan_mac": LAN_MAC_0.hex(), "client_gen": 1, "flags": 1, "dst_port": 1}
        ],
        "static_rules": make_static_rules(static_rules),
        "flows": flow_list,
        "ul_aggregates": ul_aggs,
        "dl_batches": dl_batches,
    }


def run_batch_eval_mode(vp_bin: Path, elf: Path, run_dir: Path, opt: str, packets: int) -> list[dict]:
    cases = [
        ("poll_b1",       1,  "poll", 0.0,    0,     True),
        ("poll_b8",       8,  "poll", 0.0,    0,     True),
        ("poll_b16",      16, "poll", 0.0,    0,     True),
        ("wfi_b16",       16, "wfi",  0.0,    0,     True),
        ("irq_pkt_b1",    1,  "irq",  0.0,    0,     False),
        ("irq_batch_b4",  4,  "irq",  0.0,    0,     True),
        ("irq_batch_b8",  8,  "irq",  0.0,    0,     True),
        ("irq_batch_b16", 16, "irq",  0.0,    0,     True),
        ("irq_b16_1ms2k", 16, "irq",  1000.0, 2000,  True),
    ]
    rows = []
    print(f"\n=== V0.9.5.1 RNDIS Batch Scheduling & IRQ Coalescing ({packets} pkts, 297 B, 330 Mbps, 200 MHz, -{opt}) ===")
    print(
        f"{'Case':15s} {'L3 Mbps':>8s} {'USB MB/s':>8s} {'Cyc/Frm':>8s} {'Headrm':>7s} "
        f"{'Unwrap':>6s} {'NAT':>6s} {'Encap':>6s} {'DMA':>6s} {'Sched':>6s} {'ISR':>6s} {'ExtIRQ':>6s}"
    )
    for label, bsz, irq_m, tick_u, bg_c, coal in cases:
        sc = build_330mbps_rndis_scenario(packets, bsz, coalesce_dtd_irq=coal)
        res = run_vp_rndis(
            vp_bin, elf, sc, run_dir, label,
            irq_mode=irq_m, tick_us=tick_u, bg_cycles=bg_c, sim_us=100000.0,
        )
        pc = res["phase_cycles_per_frame"]
        fw = res["fw_counters"]
        row = {
            "case": label,
            "batch_size": bsz,
            "irq_mode": irq_m,
            "total_frames": res["total_frames"],
            "total_l3_mbps": round(res["total_l3_mbps"], 2),
            "usb_wire_mb_s": round(res["usb_wire_mb_s"], 2),
            "total_cyc_per_frame": round(pc["total"], 1),
            "cpu_headroom_pct": round(res["cpu_headroom_pct"], 2),
            "unwrap_cyc": round(pc["unwrap"], 1),
            "nat_cyc": round(pc["nat"], 1),
            "encap_cyc": round(pc["encap"], 1),
            "dma_cyc": round(pc["dma"], 1),
            "sched_cyc": round(pc["sched"], 1),
            "isr_cyc": round(pc["isr"], 1),
            "ext_irq_count": fw["ext_irq_count"],
            "timer_irq_count": fw["timer_irq_count"],
            "wfi_count": fw["wfi_count"],
        }
        rows.append(row)
        print(
            f"{label:15s} {row['total_l3_mbps']:8.2f} {row['usb_wire_mb_s']:8.2f} "
            f"{row['total_cyc_per_frame']:8.1f} {row['cpu_headroom_pct']:6.1f}% "
            f"{row['unwrap_cyc']:6.1f} {row['nat_cyc']:6.1f} {row['encap_cyc']:6.1f} "
            f"{row['dma_cyc']:6.1f} {row['sched_cyc']:6.1f} {row['isr_cyc']:6.1f} {row['ext_irq_count']:6d}"
        )

    # Assert IRQ coalescing savings: irq_batch_b16 must have drastically fewer IRQs & lower ISR cycles than irq_pkt_b1
    r_pkt = next(r for r in rows if r["case"] == "irq_pkt_b1")
    r_b16 = next(r for r in rows if r["case"] == "irq_batch_b16")
    saved_isr = r_pkt["isr_cyc"] - r_b16["isr_cyc"]
    saved_tot = r_pkt["total_cyc_per_frame"] - r_b16["total_cyc_per_frame"]
    assert r_b16["ext_irq_count"] < r_pkt["ext_irq_count"] // 5, "Expected >=5x IRQ reduction with batch=16"
    assert saved_isr > 40.0, f"Expected >40 cyc/frame ISR savings, got {saved_isr:.1f}"
    print(
        f"\nPASS [V0.9.5.1 Batch/IRQ/{opt}] irq_batch_b16 saved {saved_isr:.1f} ISR cyc/frame "
        f"({saved_tot:.1f} total cyc/frame) vs irq_pkt_b1; ext_irq {r_pkt['ext_irq_count']} -> {r_b16['ext_irq_count']}"
    )
    (run_dir / "batch_eval_report.json").write_text(json.dumps(rows, indent=2))
    return rows


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("golden", "backpressure", "batch_eval", "all"), default="all")
    parser.add_argument("--opt", choices=("O2", "Os"), default="O2")
    parser.add_argument("--packets", type=int, default=480)
    args = parser.parse_args()

    vp_bin = build(with_vpp=True)
    run_dir = Path(tempfile.mkdtemp(prefix=f"n22-rndis-{args.mode}-", dir=BUILD))
    print(f"Run directory: {run_dir}")
    elf = build_rndis_fw(run_dir, args.opt)

    if args.mode in ("golden", "all"):
        run_golden_mode(vp_bin, elf, run_dir, args.opt)
    if args.mode in ("backpressure", "all"):
        run_backpressure_mode(vp_bin, elf, run_dir, args.opt)
    if args.mode in ("batch_eval", "all"):
        run_batch_eval_mode(vp_bin, elf, run_dir, args.opt, args.packets)
    return 0


if __name__ == "__main__":
    sys.exit(main())
