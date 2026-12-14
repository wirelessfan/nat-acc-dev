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
from build_vp import BUILD, build  # noqa: E402
from n22_bidi_fw_replay import compile_firmware  # noqa: E402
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
    return compile_firmware(out_dir, "n22_rndis_fw.c", "n22_rndis_fw", opt=f"-{opt}")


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
    allow_fail: bool = False,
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
    if proc.returncode != 0 and not allow_fail:
        raise RuntimeError(
            f"VP++ RNDIS replay [{tag}] failed (rc={proc.returncode}):\n{proc.stdout}\n{proc.stderr}"
        )
    res = json.loads(out_path.read_text()) if out_path.exists() else {}
    res["_returncode"] = proc.returncode
    if allow_fail:
        return res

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
    # 1:2 UL:DL ratio with remainder tail batch so exact total_packets are generated
    ul_total = total_packets // 3
    dl_total = total_packets - ul_total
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
    b = 0
    for start in range(0, ul_total, batch_size):
        n_cur = min(batch_size, ul_total - start)
        frames = [ul_eth_by_flow[(start + k) % flows] for k in range(n_cur)]
        wire = pack_rndis_rx_aggregate(frames, pad_in_msg_len=False, align=4).wire_bytes
        arrs = [round(10.0 + (start + k) * ul_gap_us, 3) for k in range(n_cur)]
        ul_aggs.append({
            "batch_id": b,
            "arrival_us": round(10.0 + (start + n_cur) * ul_gap_us, 3),
            "first_frame_id": fid,
            "expected_frames": n_cur,
            "now_tick": 1 + b,
            "frame_arrivals_us": arrs,
            "wire_hex": wire.hex(),
        })
        fid += n_cur
        b += 1

    dl_batches = []
    b = 0
    for start in range(0, dl_total, batch_size):
        n_cur = min(batch_size, dl_total - start)
        l3s = [dl_l3_by_flow[(start + k) % flows].hex() for k in range(n_cur)]
        arrs = [round(10.0 + (start + k) * dl_gap_us, 3) for k in range(n_cur)]
        dl_batches.append({
            "batch_id": b,
            "arrival_us": round(10.0 + (start + n_cur) * dl_gap_us, 3),
            "first_frame_id": fid,
            "now_tick": 1 + b,
            "frame_arrivals_us": arrs,
            "l3_hex": l3s,
        })
        fid += n_cur
        b += 1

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



def run_p0_p1_guard_mode(vp_bin: Path, elf: Path, run_dir: Path, opt: str) -> None:
    """V0.9.5.1 Patch 1: Deterministic regression guards for all P0-1..P0-3 and P1-1..P1-2 fixes."""
    from rndis_models import decode_rndis_rx_aggregate
    lan_ip = "192.168.1.10"
    rem_ip = "198.51.100.10"
    base_flow = {
        "idx": 0, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
        "lan_ip": ip_u32(lan_ip), "remote_ip": ip_u32(rem_ip),
        "lan_port": 40000, "remote_port": 443,
    }
    wan_port = encode_wan_port(0, 0)
    base_clients = [
        {"idx": 0, "lan_ip": ip_u32(lan_ip), "lan_mac": LAN_MAC_0.hex(), "client_gen": 1, "flags": 1, "dst_port": 1}
    ]

    # --- P0-1: 5 simultaneous DL batches x 16 frames = 80 frames (> 64-slot DL pool) ---
    dl_batches_p01 = []
    expected_dl_p01 = []
    fid = 0
    for b in range(5):
        l3s = []
        for k in range(16):
            plen = 120 + ((b * 16 + k) % 40)
            payload = bytes([(b * 37 + k * 13 + j) & 0xFF for j in range(plen - 40)])
            dl_l3 = tcp_packet(rem_ip, 443, WAN_IP, wan_port, payload, ttl=64)
            l3s.append(dl_l3.hex())
            exp_l3 = expected_dnat(dl_l3, lan_ip, 40000)
            expected_dl_p01.append(LAN_MAC_0 + GW_MAC + b"\x08\x00" + exp_l3)
        dl_batches_p01.append({
            "batch_id": b, "arrival_us": 10.0, "first_frame_id": fid, "now_tick": 1 + b, "l3_hex": l3s
        })
        fid += 16
    sc_p01 = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow], "ul_aggregates": [], "dl_batches": dl_batches_p01,
    }
    res_p01 = run_vp_rndis(vp_bin, elf, sc_p01, run_dir, "p01_dl_slot_bp", irq_mode="irq", sim_us=50000.0)
    assert res_p01["dl_frames_done"] == 80, f"P0-1 expected 80 DL frames, got {res_p01['dl_frames_done']}"
    assert res_p01["dl_backpressure_count"] >= 1, "P0-1 expected DL slot backpressure >= 1"
    decoded_eths = []
    for tc in res_p01["tx_completions"]:
        assert tc["total_bytes"] <= 16384
        dec = decode_rndis_rx_aggregate(bytes.fromhex(tc["wire_hex"]), usb_term_policy=True)
        assert dec.error_offset is None
        for f in dec.frames:
            decoded_eths.append(f.eth_bytes)
    assert len(decoded_eths) == 80, f"P0-1 decoded {len(decoded_eths)} != 80"
    for idx_f, (got_e, exp_e) in enumerate(zip(decoded_eths, expected_dl_p01)):
        assert got_e == exp_e, f"P0-1 DL slot wraparound corruption at frame {idx_f}"

    # --- P0-2: 16 x 1460 B DL frames in one batch (24,318 B > 16 KiB) -> auto-split into 2 <=16 KiB TX aggs ---
    l3s_p02 = []
    exp_eth_p02 = []
    for k in range(16):
        payload = bytes([(0x50 + k + j) & 0xFF for j in range(1460 - 40)])
        dl_l3 = tcp_packet(rem_ip, 443, WAN_IP, wan_port, payload, ttl=64)
        l3s_p02.append(dl_l3.hex())
        exp_eth_p02.append(LAN_MAC_0 + GW_MAC + b"\x08\x00" + expected_dnat(dl_l3, lan_ip, 40000))
    sc_p02 = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow], "ul_aggregates": [],
        "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": l3s_p02}],
    }
    res_p02 = run_vp_rndis(vp_bin, elf, sc_p02, run_dir, "p02_16k_split", irq_mode="irq", sim_us=50000.0)
    assert not res_p02["buf_overflow_err"]
    assert res_p02["tx_agg_splits"] == 1, f"P0-2 expected 1 auto-split, got {res_p02['tx_agg_splits']}"
    assert len(res_p02["tx_completions"]) == 2
    assert res_p02["max_tx_agg_bytes"] <= 16384
    assert res_p02["tx_completions"][0]["frame_count"] == 10 and res_p02["tx_completions"][0]["total_bytes"] == 15198
    assert res_p02["tx_completions"][1]["frame_count"] == 6 and res_p02["tx_completions"][1]["total_bytes"] == 9118
    got_eth_p02 = []
    for tc in res_p02["tx_completions"]:
        dec = decode_rndis_rx_aggregate(bytes.fromhex(tc["wire_hex"]), usb_term_policy=True)
        assert dec.error_offset is None
        got_eth_p02.extend(f.eth_bytes for f in dec.frames)
    assert got_eth_p02 == exp_eth_p02, "P0-2 split TX aggregates byte mismatch"

    # --- P0-3: Two packets spaced 12.44 us apart in IRQ+WFI mode with NO tick (tick_us=0) ---
    for gap_us in (12.44, 12.10, 12.80):
        dl_p1 = tcp_packet(rem_ip, 443, WAN_IP, wan_port, b"A" * 257, ttl=64)
        dl_p2 = tcp_packet(rem_ip, 443, WAN_IP, wan_port, b"B" * 257, ttl=64)
        sc_p03 = {
            "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
            "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
            "flows": [base_flow], "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_p1.hex()]},
                {"batch_id": 1, "arrival_us": 10.0 + gap_us, "first_frame_id": 1, "now_tick": 2, "l3_hex": [dl_p2.hex()]},
            ],
        }
        res_p03 = run_vp_rndis(
            vp_bin, elf, sc_p03, run_dir, f"p03_wfi_gap_{int(gap_us * 100)}",
            irq_mode="irq", tick_us=0.0, bg_cycles=0, sim_us=5000.0,
        )
        assert res_p03["sim_done"] and res_p03["dl_frames_done"] == 2
        assert res_p03["span_us"] < 100.0, f"P0-3 lost wakeup: span_us={res_p03['span_us']}"

    # --- P1-1: DL all-PUNT (TX = 0 B) must report dl_l3_mbps == 0.0 ---
    punt_l3 = tcp_packet(rem_ip, 443, WAN_IP, 55555, b"P" * 257, ttl=64)
    sc_p11 = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow], "ul_aggregates": [],
        "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [punt_l3.hex()] * 8}],
    }
    res_p11 = run_vp_rndis(vp_bin, elf, sc_p11, run_dir, "p11_dl_punt_zero", irq_mode="irq", sim_us=20000.0)
    assert res_p11["dl_l3_bytes"] == 0 and res_p11["dl_wire_bytes"] == 0
    assert res_p11["dl_l3_mbps"] == 0.0 and res_p11["total_l3_mbps"] == 0.0

    # --- P1-2: UL declared 17 frames, wire has 16 -> MUST return non-zero rc ---
    ul_p = tcp_packet(lan_ip, 40000, rem_ip, 443, b"U" * 257, ttl=64)
    agg_16 = pack_rndis_rx_aggregate([eth_frame(ul_p)] * 16)
    sc_p12 = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow],
        "ul_aggregates": [{
            "batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 17,
            "now_tick": 1, "wire_hex": agg_16.wire_bytes.hex(),
        }],
        "dl_batches": [],
    }
    res_p12 = run_vp_rndis(vp_bin, elf, sc_p12, run_dir, "p12_ul_count_mismatch", irq_mode="irq", sim_us=20000.0, allow_fail=True)
    assert res_p12["_returncode"] != 0 and not res_p12.get("ul_count_ok", True), "P1-2 failed to reject 17 vs 16 UL mismatch"

    # --- Patch 2 P1-3a: [17, 15] vs [16, 16] (global sum equal=32, per-owner wrong) -> MUST fail ---
    sc_p13a = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow],
        "ul_aggregates": [
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 17, "now_tick": 1, "wire_hex": agg_16.wire_bytes.hex()},
            {"batch_id": 1, "arrival_us": 60.0, "first_frame_id": 16, "expected_frames": 15, "now_tick": 2, "wire_hex": agg_16.wire_bytes.hex()},
        ],
        "dl_batches": [],
    }
    res_p13a = run_vp_rndis(vp_bin, elf, sc_p13a, run_dir, "p13a_ul_17_15_mismatch", irq_mode="irq", sim_us=20000.0, allow_fail=True)
    assert res_p13a["_returncode"] != 0 and not res_p13a.get("ul_count_ok", True), "P1-3a failed to reject [17,15] vs [16,16]"

    # --- Patch 2 P1-3b: [0, 0] vs [16, 16] (zero expected bypass) -> MUST fail ---
    sc_p13b = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow],
        "ul_aggregates": [
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 0, "now_tick": 1, "wire_hex": agg_16.wire_bytes.hex()},
            {"batch_id": 1, "arrival_us": 60.0, "first_frame_id": 16, "expected_frames": 0, "now_tick": 2, "wire_hex": agg_16.wire_bytes.hex()},
        ],
        "dl_batches": [],
    }
    res_p13b = run_vp_rndis(vp_bin, elf, sc_p13b, run_dir, "p13b_ul_0_0_mismatch", irq_mode="irq", sim_us=20000.0, allow_fail=True)
    assert res_p13b["_returncode"] != 0 and not res_p13b.get("ul_count_ok", True), "P1-3b failed to reject [0,0] vs [16,16]"

    # --- Patch 2 P0-1a & P0-1b: DL middle-frame DMA2 AXI_ERR (hdr mode=1 & payload mode=2) -> clean 715 B 2-frame agg ---
    dl_3f = [tcp_packet(rem_ip, 443, WAN_IP, wan_port, bytes([(0x30 + k + j) & 0xFF for j in range(257)]), ttl=64) for k in range(3)]
    exp_3f_eth = [LAN_MAC_0 + GW_MAC + b"\x08\x00" + expected_dnat(p, lan_ip, 40000) for p in dl_3f]
    for mode_id, mtag in ((1, "hdr"), (2, "pay")):
        sc_dl_err = {
            "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
            "inject_dma2_err_frame": 1, "inject_dma2_err_mode": mode_id,
            "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
            "flows": [base_flow], "ul_aggregates": [],
            "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_3f]}],
        }
        res_de = run_vp_rndis(vp_bin, elf, sc_dl_err, run_dir, f"p01_dl_dma2_{mtag}", irq_mode="irq", sim_us=20000.0)
        assert res_de["fw_counters"]["dma_err_count"] == 1
        assert len(res_de["tx_completions"]) == 1
        tc = res_de["tx_completions"][0]
        assert tc["frame_count"] == 2 and tc["total_bytes"] == 715, f"P0-1 {mtag}: got {tc['frame_count']} frms / {tc['total_bytes']} B (expected 2 / 715 B)"
        dec = decode_rndis_rx_aggregate(bytes.fromhex(tc["wire_hex"]), usb_term_policy=True)
        assert dec.error_offset is None and len(dec.frames) == 2
        assert [f.eth_bytes for f in dec.frames] == [exp_3f_eth[0], exp_3f_eth[2]], f"P0-1 {mtag}: decoded frames mismatch"
        assert res_de["dl_l3_bytes"] == 297 * 2

    # --- Patch 2 P0-1c: DL 512 B USB-term 1 B write DMA2 AXI_ERR (mode=3) -> abort publishing corrupt 512 B agg ---
    dl_512 = tcp_packet(rem_ip, 443, WAN_IP, wan_port, b"Z" * 414, ttl=64)  # 454 B L3 -> 44+14+454 = 512 B
    sc_term_err = {
        "wan_ip": WAN_IP_U32, "dtd_depth": 4, "dtd_us": 3.0, "usb_term_policy": 1,
        "inject_dma2_err_frame": 0, "inject_dma2_err_mode": 3,
        "coalesce_dtd_irq": True, "clients": base_clients, "static_rules": [],
        "flows": [base_flow], "ul_aggregates": [],
        "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_512.hex()]}],
    }
    res_te = run_vp_rndis(vp_bin, elf, sc_term_err, run_dir, "p01_dl_usb_term_err", irq_mode="irq", sim_us=20000.0)
    assert res_te["fw_counters"]["dma_err_count"] == 1
    assert res_te["fw_counters"]["tx_aborts"] == 1
    assert len(res_te["tx_completions"]) == 0, "P0-1c must abort publishing corrupt 512 B aggregate"
    assert res_te["dl_l3_bytes"] == 0 and res_te["dl_fwd_frames"] == 0 and res_te["dl_l3_mbps"] == 0.0

    # --- Patch 2 P1-2: First-frame timer causality unit check ([0, 20, 100] @ 50 us -> emit at 50 us & 150 us) ---
    _tb, _tw = _dynamic_coalesce_events([(0.0, 0, b"a" * 100), (20.0, 1, b"b" * 100), (100.0, 2, b"c" * 100)], timeout_us=50.0)
    assert len(_tb) == 2 and abs(_tb[0][0] - 50.0) < 1e-6 and abs(_tb[1][0] - 150.0) < 1e-6, f"P1-2 timer failed: {_tb}"
    assert abs(_tw - 130.0) < 1e-6, f"P1-2 agg_wait expected 130.0 us, got {_tw}"

    print(
        f"PASS [V0.9.5.1 P0/P1 Guard/{opt}] "
        f"P0-1(80-frm bp + DL DMA2 hdr/pay->715B + 512B USB-term abort) + "
        f"P0-2(16x1460B split->15198B+9118B) + P0-3(12.44us WFI no-tick) + "
        f"P1-1(DL punt=0.0) + P1-2(timer=50/150us) + P1-3(17/16, 17+15/16+16, 0+0/16+16 rejected)!"
    )


def _dynamic_coalesce_events(
    events: list[tuple[float, int, bytes]],
    *,
    max_frames: int = 16,
    max_bytes: int = 16000,
    timeout_us: float = 50.0,
    overhead_per_frame: int = 64,
    fixed_batch: int = 0,
) -> tuple[list[tuple[float, list[tuple[float, int, bytes]]]], float]:
    """Causal first-frame timer batcher (or fixed_batch for T4).

    - Full by max_frames -> emit immediately at cur_ts[-1].
    - Overflow by max_bytes within timeout -> emit immediately at triggering packet's arrival ti.
    - Closed by timeout_us (next packet > t0 + timeout_us, or end of stream with timeout_us > 0)
      -> emit at t0 + timeout_us (no lookahead).
    """
    batches: list[tuple[float, list[tuple[float, int, bytes]]]] = []
    agg_wait_sum = 0.0
    n = len(events)
    i = 0
    while i < n:
        t0, fid0, pkt0 = events[i]
        cur = [(t0, fid0, pkt0)]
        cur_bytes = len(pkt0) + overhead_per_frame
        i += 1
        limit_f = fixed_batch if fixed_batch > 0 else max_frames
        emit_t = t0
        closed_early = False
        while i < n and len(cur) < limit_f:
            ti, fidi, pkti = events[i]
            if fixed_batch == 0 and (ti - t0) > timeout_us:
                emit_t = t0 + timeout_us
                closed_early = True
                break
            nxt_bytes = len(pkti) + overhead_per_frame
            if cur_bytes + nxt_bytes > max_bytes:
                emit_t = ti
                closed_early = True
                break
            cur.append((ti, fidi, pkti))
            cur_bytes += nxt_bytes
            i += 1
        if not closed_early:
            if fixed_batch > 0 or len(cur) >= limit_f or timeout_us <= 0.0:
                emit_t = cur[-1][0]
            else:
                emit_t = t0 + timeout_us
        for ts, _, _ in cur:
            agg_wait_sum += max(0.0, emit_t - ts)
        batches.append((emit_t, cur))
    return batches, agg_wait_sum


def build_tier_scenario(
    tier: str,
    *,
    dl_mbps: float,
    ul_mbps: float,
    users: int,
    flows_per_user: int,
    total_frames: int,
    timeout_us: float = 50.0,
    static_rules: int = 16,
) -> tuple[dict, dict[int, bytes], dict[int, bytes], float]:
    """Build T1/T1_ack1/T2/T3/T4 graded business scenarios with dynamic batching & byte-level expected maps."""
    clients = []
    flows = []
    total_flows = users * flows_per_user
    for u in range(users):
        mac = bytes([0x02, 0x00, 0x00, 0x00, 0x00, 0x10 + u])
        clients.append({
            "idx": u,
            "lan_ip": ip_u32(f"192.168.1.{10 + u}"),
            "lan_mac": mac.hex(),
            "client_gen": 1,
            "flags": 1,
            "dst_port": 1,
        })
    for fidx in range(total_flows):
        u = fidx // flows_per_user
        local_f = fidx % flows_per_user
        flows.append({
            "idx": fidx,
            "proto": 1,
            "client_idx": u,
            "client_gen": 1,
            "port_gen": 0,
            "lan_ip": ip_u32(f"192.168.1.{10 + u}"),
            "remote_ip": ip_u32(f"198.51.100.{10 + (fidx % 200)}"),
            "lan_port": 40000 + local_f,
            "remote_port": 443 + (fidx % 16),
        })

    # Build unified chronological schedule: (ts_us, prio, is_dl, fidx, plen, seq_idx)
    # prio=0 for data, prio=1 for ACK so causal ordering holds even on equal timestamps.
    sched: list[tuple[float, int, bool, int, int, int]] = []
    if tier in ("T1", "T1_ack1"):
        ack_every = 2 if tier == "T1" else 1
        rate_ratio = dl_mbps / ul_mbps
        ack_term = 40.0 / ack_every
        data_ratio = (rate_ratio * 1460.0 - ack_term) / (1460.0 - rate_ratio * ack_term)
        total_data = int(round(total_frames / (1.0 + 1.0 / ack_every)))
        n_ul_data = max(ack_every, int(round(total_data / (1.0 + data_ratio) / ack_every)) * ack_every)
        n_dl_data = max(ack_every, int(round((total_data - n_ul_data) / ack_every)) * ack_every)

        # Compute exact common time window for target DL & UL rates
        dl_est_bytes = n_dl_data * 1460 + (n_ul_data // ack_every) * 40
        ul_est_bytes = n_ul_data * 1460 + (n_dl_data // ack_every) * 40
        t_dl_win = (dl_est_bytes * 8.0) / dl_mbps
        t_ul_win = (ul_est_bytes * 8.0) / ul_mbps
        dl_data_gap = t_dl_win / max(1, n_dl_data)
        ul_data_gap = t_ul_win / max(1, n_ul_data)

        dl_flow_cnt = [0] * total_flows
        ul_flow_cnt = [0] * total_flows
        seq_i = 0
        for i in range(n_dl_data):
            fidx = i % total_flows
            ts = 10.0 + i * dl_data_gap
            sched.append((ts, 0, True, fidx, 1460, seq_i))
            seq_i += 1
            dl_flow_cnt[fidx] += 1
            if (dl_flow_cnt[fidx] % ack_every) == 0:
                # Reverse UL ACK on the exact same flow after DL data arrives
                sched.append((ts + 1.0, 1, False, fidx, 40, seq_i))
                seq_i += 1
        for i in range(n_ul_data):
            fidx = i % total_flows
            ts = 10.0 + i * ul_data_gap
            sched.append((ts, 0, False, fidx, 1460, seq_i))
            seq_i += 1
            ul_flow_cnt[fidx] += 1
            if (ul_flow_cnt[fidx] % ack_every) == 0:
                # Reverse DL ACK on the exact same flow after UL data arrives
                sched.append((ts + 1.0, 1, True, fidx, 40, seq_i))
                seq_i += 1
    elif tier in ("T2", "T3"):
        mix = [40, 220, 820, 1460, 1460]
        n_dl = int(round(total_frames * dl_mbps / (dl_mbps + ul_mbps)))
        n_ul = total_frames - n_dl
        t_ul = 10.0
        for i in range(n_ul):
            plen = mix[i % len(mix)]
            sched.append((t_ul, 0, False, i % total_flows, plen, i))
            t_ul += (plen * 8.0) / ul_mbps
        t_dl = 10.0
        for i in range(n_dl):
            plen = mix[i % len(mix)]
            sched.append((t_dl, 0, True, i % total_flows, plen, n_ul + i))
            t_dl += (plen * 8.0) / dl_mbps
    else:
        n_dl = (total_frames * 2) // 3
        n_ul = total_frames - n_dl
        t_ul = 10.0
        for i in range(n_ul):
            sched.append((t_ul, 0, False, i % total_flows, 297, i))
            t_ul += (297 * 8.0) / ul_mbps
        t_dl = 10.0
        for i in range(n_dl):
            sched.append((t_dl, 0, True, i % total_flows, 297, n_ul + i))
            t_dl += (297 * 8.0) / dl_mbps

    # Sort both directions onto a single unified timeline before advancing per-flow TCP seq/ack
    sched.sort(key=lambda x: (x[0], x[1], x[5]))

    flow_ul_seq = [100000 + fidx * 10000 for fidx in range(total_flows)]
    flow_dl_seq = [500000 + fidx * 10000 for fidx in range(total_flows)]

    ul_events: list[tuple[float, int, bytes]] = []
    dl_events: list[tuple[float, int, bytes]] = []
    exp_ul_l3: dict[int, bytes] = {}
    exp_dl_eth: dict[int, bytes] = {}

    ul_items_raw: list[tuple[float, int, bytes, bytes]] = []
    dl_items_raw: list[tuple[float, int, bytes, bytes]] = []
    for idx_e, (ts, _prio, is_dl, fidx, plen, _seqi) in enumerate(sched):
        f = flows[fidx]
        lan_ip_s = str(ipaddress.IPv4Address(f["lan_ip"]))
        rem_ip_s = str(ipaddress.IPv4Address(f["remote_ip"]))
        wport = encode_wan_port(fidx, f["port_gen"])
        pay_len = max(0, plen - 40)
        if not is_dl:
            payload = bytes([(idx_e + j) & 0xFF for j in range(pay_len)])
            l3 = tcp_packet(
                lan_ip_s, f["lan_port"], rem_ip_s, f["remote_port"], payload, ttl=64,
                seq=flow_ul_seq[fidx], ack=flow_dl_seq[fidx],
            )
            flow_ul_seq[fidx] = (flow_ul_seq[fidx] + pay_len) & 0xFFFFFFFF
            ul_items_raw.append((ts, fidx, eth_frame(l3), expected_snat(l3, WAN_IP, wport)))
        else:
            payload = bytes([(0x80 + idx_e + j) & 0xFF for j in range(pay_len)])
            l3 = tcp_packet(
                rem_ip_s, f["remote_port"], WAN_IP, wport, payload, ttl=64,
                seq=flow_dl_seq[fidx], ack=flow_ul_seq[fidx],
            )
            flow_dl_seq[fidx] = (flow_dl_seq[fidx] + pay_len) & 0xFFFFFFFF
            exp_l3 = expected_dnat(l3, lan_ip_s, f["lan_port"])
            cl_mac = bytes.fromhex(clients[f["client_idx"]]["lan_mac"])
            dl_items_raw.append((ts, fidx, l3, cl_mac + GW_MAC + b"\x08\x00" + exp_l3))

    # Assign contiguous frame IDs per direction (ul_aggs first, then dl_batches)
    fid = 0
    for ts, _fidx, eth_b, exp_snat_b in ul_items_raw:
        exp_ul_l3[fid] = exp_snat_b
        ul_events.append((ts, fid, eth_b))
        fid += 1
    for ts, _fidx, l3_b, exp_dl_b in dl_items_raw:
        exp_dl_eth[fid] = exp_dl_b
        dl_events.append((ts, fid, l3_b))
        fid += 1

    fixed_b = 16 if tier == "T4" else 0
    ul_batches, ul_agg_wait = _dynamic_coalesce_events(
        ul_events, max_frames=16, max_bytes=16000, timeout_us=timeout_us, overhead_per_frame=48, fixed_batch=fixed_b
    )
    dl_batches_raw, dl_agg_wait = _dynamic_coalesce_events(
        dl_events, max_frames=16, max_bytes=16000, timeout_us=timeout_us, overhead_per_frame=64, fixed_batch=fixed_b
    )

    ul_aggs = []
    for b, (emit_t, items) in enumerate(ul_batches):
        wire = pack_rndis_rx_aggregate([eth for _, _, eth in items])
        ul_aggs.append({
            "batch_id": b,
            "arrival_us": round(emit_t, 3),
            "first_frame_id": items[0][1],
            "expected_frames": len(items),
            "now_tick": 1 + b,
            "frame_arrivals_us": [round(ts, 3) for ts, _, _ in items],
            "wire_hex": wire.wire_bytes.hex(),
        })

    dl_batches = []
    for b, (emit_t, items) in enumerate(dl_batches_raw):
        dl_batches.append({
            "batch_id": b,
            "arrival_us": round(emit_t, 3),
            "first_frame_id": items[0][1],
            "now_tick": 1 + b,
            "frame_arrivals_us": [round(ts, 3) for ts, _, _ in items],
            "l3_hex": [l3.hex() for _, _, l3 in items],
        })

    mean_agg_wait_us = (ul_agg_wait + dl_agg_wait) / max(1, total_frames)
    sc = {
        "wan_ip": WAN_IP_U32,
        "dtd_depth": 16,
        "dtd_us": 3.0,
        "usb_term_policy": 1,
        "coalesce_dtd_irq": True,
        "clients": clients,
        "static_rules": make_static_rules(static_rules),
        "flows": flows,
        "ul_aggregates": ul_aggs,
        "dl_batches": dl_batches,
    }
    return sc, exp_ul_l3, exp_dl_eth, mean_agg_wait_us


def run_tiers_mode(vp_bin: Path, elf: Path, run_dir: Path, opt: str, packets: int) -> list[dict]:
    """V0.9.5.1 Patch 1: Four-tier product & stress benchmark (T1, T1_ack1, T2, T3, T4)."""
    from rndis_models import decode_rndis_rx_aggregate
    specs = [
        ("T1",      220.0, 110.0, 1,  16, 50.0, 1000.0, 2000),
        ("T1_ack1", 220.0, 110.0, 1,  16, 50.0, 1000.0, 2000),
        ("T2",      100.0,  75.0, 4,   8, 50.0, 1000.0, 2000),
        ("T3",       80.0,  50.0, 16,  8, 50.0, 1000.0, 2000),
        ("T4",      220.0, 110.0, 1,  16,  0.0,    0.0,    0),
    ]
    rows = []
    print(f"\n=== V0.9.5.1 Patch 2 Graded Tiers ({packets} frms, 200 MHz, 16 static rules, IRQ+1ms+1%bg, -{opt}) ===")
    print(
        f"{'Tier':8s} {'DL/UL Mbps':>13s} {'USB MB/s':>8s} {'kpps':>7s} {'Cyc/Frm':>8s} {'Headrm':>7s} "
        f"{'UL E2E':>7s} {'DL E2E':>7s} {'AggW':>6s} {'SW Hit':>7s} {'DMA1/f':>6s}"
    )
    def _verify_tcp_ack_causality(sc_obj: dict, tier_name: str) -> None:
        import struct as _st
        wport_to_fidx = {encode_wan_port(f["idx"], f["port_gen"]): f["idx"] for f in sc_obj["flows"]}
        lport_to_fidx = {(f["lan_ip"], f["lan_port"], f["remote_ip"], f["remote_port"]): f["idx"] for f in sc_obj["flows"]}
        events_chk = []
        for agg in sc_obj["ul_aggregates"]:
            dec = decode_rndis_rx_aggregate(bytes.fromhex(agg["wire_hex"]), usb_term_policy=True)
            assert dec.error_offset is None
            for ts, frm in zip(agg["frame_arrivals_us"], dec.frames):
                l3 = frm.eth_bytes[14:]
                sip, dip = _st.unpack("!II", l3[12:20])
                sp, dp, seq_v, ack_v = _st.unpack("!HHII", l3[20:32])
                pay_l = len(l3) - 40
                fidx = lport_to_fidx[(sip, sp, dip, dp)]
                events_chk.append((ts, 0 if pay_l > 0 else 1, False, fidx, pay_l, seq_v, ack_v))
        for b in sc_obj["dl_batches"]:
            for ts, h in zip(b["frame_arrivals_us"], b["l3_hex"]):
                l3 = bytes.fromhex(h)
                sp, dp, seq_v, ack_v = _st.unpack("!HHII", l3[20:32])
                pay_l = len(l3) - 40
                fidx = wport_to_fidx[dp]
                events_chk.append((ts, 0 if pay_l > 0 else 1, True, fidx, pay_l, seq_v, ack_v))
        events_chk.sort(key=lambda x: (x[0], x[1]))
        n_f = len(sc_obj["flows"])
        init_ul = [100000 + i * 10000 for i in range(n_f)]
        init_dl = [500000 + i * 10000 for i in range(n_f)]
        cur_ul = list(init_ul)
        cur_dl = list(init_dl)
        ul_stuck = dl_stuck = ul_future = dl_future = 0
        for _ts, _p, is_dl, fidx, pay_l, seq_v, ack_v in events_chk:
            if not is_dl:
                if pay_l == 0:
                    if ack_v == init_dl[fidx]:
                        ul_stuck += 1
                    if ack_v > cur_dl[fidx]:
                        ul_future += 1
                else:
                    cur_ul[fidx] = (seq_v + pay_l) & 0xFFFFFFFF
            else:
                if pay_l == 0:
                    if ack_v == init_ul[fidx]:
                        dl_stuck += 1
                    if ack_v > cur_ul[fidx]:
                        dl_future += 1
                else:
                    cur_dl[fidx] = (seq_v + pay_l) & 0xFFFFFFFF
        assert (ul_stuck, dl_stuck, ul_future, dl_future) == (0, 0, 0, 0), (
            f"{tier_name}: TCP ACK causality violation: ul_stuck={ul_stuck}, dl_stuck={dl_stuck}, "
            f"ul_future={ul_future}, dl_future={dl_future}"
        )

    for tier, dl_m, ul_m, users, fpu, tout, tick_u, bg_c in specs:
        sc, exp_ul, exp_dl, mean_agg_w = build_tier_scenario(
            tier, dl_mbps=dl_m, ul_mbps=ul_m, users=users, flows_per_user=fpu,
            total_frames=packets, timeout_us=tout,
        )
        if tier in ("T1", "T1_ack1"):
            _verify_tcp_ack_causality(sc, tier)
        res = run_vp_rndis(
            vp_bin, elf, sc, run_dir, f"tier_{tier}",
            irq_mode="irq", tick_us=tick_u, bg_cycles=bg_c, sim_us=300000.0,
        )
        dtd_map = res["dtd_l3_hex"]
        assert len(dtd_map) == len(exp_ul), f"{tier}: UL DTD count {len(dtd_map)} != {len(exp_ul)}"
        for fid_i, exp_b in exp_ul.items():
            assert bytes.fromhex(dtd_map[str(fid_i)]) == exp_b, f"{tier}: UL frame {fid_i} mismatch"
        got_dl_eth = []
        for tc in res["tx_completions"]:
            assert tc["total_bytes"] <= 16384, f"{tier}: TX agg overflow {tc['total_bytes']}"
            dec = decode_rndis_rx_aggregate(bytes.fromhex(tc["wire_hex"]), usb_term_policy=True)
            assert dec.error_offset is None
            got_dl_eth.extend(f.eth_bytes for f in dec.frames)
        exp_dl_list = [exp_dl[k] for k in sorted(exp_dl.keys())]
        assert got_dl_eth == exp_dl_list, f"{tier}: DL TX byte mismatch"

        kpps = (res["total_frames"] / res["span_us"]) * 1e3
        pc = res["phase_cycles_per_frame"]
        row = {
            "tier": tier,
            "total_frames": res["total_frames"],
            "dl_l3_mbps": round(res["dl_l3_mbps"], 2),
            "ul_l3_mbps": round(res["ul_l3_mbps"], 2),
            "total_l3_mbps": round(res["total_l3_mbps"], 2),
            "usb_wire_mb_s": round(res["usb_wire_mb_s"], 2),
            "kpps": round(kpps, 2),
            "cyc_per_frame": round(pc["total"], 1),
            "cpu_headroom_pct": round(res["cpu_headroom_pct"], 2),
            "ul_p99_us": round(res["ul_p99_us"], 1),
            "dl_p99_us": round(res["dl_p99_us"], 1),
            "ul_e2e_p99_us": round(res["ul_e2e_p99_us"], 1),
            "ul_e2e_p999_us": round(res["ul_e2e_p999_us"], 1),
            "dl_e2e_p99_us": round(res["dl_e2e_p99_us"], 1),
            "dl_e2e_p999_us": round(res["dl_e2e_p999_us"], 1),
            "sw_cache_hit_pct": round(res["sw_cache_hit_rate_pct"], 1),
            "dma1_per_frame": round(res["dma1_kicks_per_frame"], 3),
            "mean_agg_wait_us": round(res["mean_agg_wait_us"], 1),
            "p99_agg_wait_us": round(res["p99_agg_wait_us"], 1),
            "dma_wait_us": round(res["dma_wait_us"], 1),
            "peak_ul_owners": res["peak_ul_owners"],
            "peak_dl_slots": res["peak_dl_slots"],
            "dl_backpressure": res["dl_backpressure_count"],
            "max_tx_agg_bytes": res["max_tx_agg_bytes"],
        }
        rows.append(row)
        dl_ul_s = f"{row['dl_l3_mbps']:.1f}/{row['ul_l3_mbps']:.1f}"
        print(
            f"{tier:8s} {dl_ul_s:>13s} {row['usb_wire_mb_s']:8.2f} {row['kpps']:7.2f} "
            f"{row['cyc_per_frame']:8.1f} {row['cpu_headroom_pct']:6.1f}% "
            f"{row['ul_e2e_p99_us']:7.1f} {row['dl_e2e_p99_us']:7.1f} {row['mean_agg_wait_us']:6.1f} "
            f"{row['sw_cache_hit_pct']:6.1f}% {row['dma1_per_frame']:6.3f}"
        )

    print(f"\nPASS [V0.9.5.1 Tiers/{opt}] All 5 tiers (T1/T1_ack1/T2/T3/T4) byte-verified, <=16 KiB, zero leaks!")
    (run_dir / "tiers_report.json").write_text(json.dumps(rows, indent=2))
    return rows


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("golden", "backpressure", "p0_p1_guard", "tiers", "batch_eval", "all"), default="all")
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
    if args.mode in ("p0_p1_guard", "all"):
        run_p0_p1_guard_mode(vp_bin, elf, run_dir, args.opt)
    if args.mode in ("tiers", "all"):
        run_tiers_mode(vp_bin, elf, run_dir, args.opt, args.packets)
    if args.mode in ("batch_eval", "all"):
        run_batch_eval_mode(vp_bin, elf, run_dir, args.opt, args.packets)
    return 0


if __name__ == "__main__":
    sys.exit(main())
