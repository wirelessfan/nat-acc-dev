"""
FreeRTOS 32B Packet Trace format & synthetic workload generators (P1-P6).

Binary record layout (32 bytes, little-endian, matching Stage 0 FreeRTOS Rx capture):
  uint64 ts_us        (8B)  - microsecond timestamp
  uint32 src_ip       (4B)  - IPv4 source address
  uint32 dst_ip       (4B)  - IPv4 destination address
  uint16 src_port     (2B)  - TCP/UDP source port
  uint16 dst_port     (2B)  - TCP/UDP destination port
  uint16 pkt_len      (2B)  - packet length in bytes
  uint16 flags        (2B)  - bit0: SYN, bit1: FIN/RST, bit2: static_rule_hint
  uint8  proto        (1B)  - 6=TCP, 17=UDP, 1=ICMP
  uint8  direction    (1B)  - 0=UL (LAN->WAN), 1=DL (WAN->LAN)
  uint8  ttl          (1B)  - IPv4 TTL
  uint8  client_idx   (1B)  - LAN client index (0..63)
  uint8  rsvd[4]      (4B)  - reserved / zero padding
"""

from __future__ import annotations

import csv
import struct
from dataclasses import dataclass
from typing import Iterator, List
import numpy as np

TRACE_STRUCT = struct.Struct("<QIIHHHHBBBB4x")
assert TRACE_STRUCT.size == 32


@dataclass(slots=True)
class PacketEvent:
    ts_us: int
    src_ip: int
    dst_ip: int
    src_port: int
    dst_port: int
    pkt_len: int
    flags: int
    proto: int
    direction: int  # 0=UL, 1=DL
    ttl: int
    client_idx: int
    flow_id: int = -1  # optional simulator convenience tag


def read_binary_trace(path: str) -> List[PacketEvent]:
    events: List[PacketEvent] = []
    with open(path, "rb") as f:
        while True:
            chunk = f.read(TRACE_STRUCT.size)
            if len(chunk) < TRACE_STRUCT.size:
                break
            (
                ts_us, src_ip, dst_ip, src_port, dst_port,
                pkt_len, flags, proto, direction, ttl, client_idx,
            ) = TRACE_STRUCT.unpack(chunk)
            events.append(
                PacketEvent(
                    ts_us=ts_us,
                    src_ip=src_ip,
                    dst_ip=dst_ip,
                    src_port=src_port,
                    dst_port=dst_port,
                    pkt_len=pkt_len,
                    flags=flags,
                    proto=proto,
                    direction=direction,
                    ttl=ttl,
                    client_idx=client_idx,
                )
            )
    return events


def write_binary_trace(path: str, events: List[PacketEvent]) -> None:
    with open(path, "wb") as f:
        for e in events:
            f.write(
                TRACE_STRUCT.pack(
                    e.ts_us, e.src_ip, e.dst_ip, e.src_port, e.dst_port,
                    e.pkt_len, e.flags, e.proto, e.direction, e.ttl, e.client_idx,
                )
            )


def read_csv_trace(path: str) -> List[PacketEvent]:
    events: List[PacketEvent] = []
    with open(path, "r", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            events.append(
                PacketEvent(
                    ts_us=int(row["ts_us"]),
                    src_ip=int(row["src_ip"]),
                    dst_ip=int(row["dst_ip"]),
                    src_port=int(row["src_port"]),
                    dst_port=int(row["dst_port"]),
                    pkt_len=int(row["pkt_len"]),
                    flags=int(row.get("flags", 0)),
                    proto=int(row.get("proto", 6)),
                    direction=int(row.get("direction", 1)),
                    ttl=int(row.get("ttl", 64)),
                    client_idx=int(row.get("client_idx", 0)),
                    flow_id=int(row.get("flow_id", -1)),
                )
            )
    return events


def generate_synthetic_workload(
    case_name: str,
    num_packets: int = 30000,
    seed: int = 42,
) -> tuple[List[PacketEvent], dict]:
    """Generate standardized performance/decision workloads P1-P6."""
    rng = np.random.default_rng(seed)

    configs = {
        "P1_business_1500b": {
            "target_pps": 17000,
            "active_flows": 64,
            "zipf_alpha": 1.2,
            "dist": "zipf",
            "pkt_len_mode": "1500b",
            "clients": 8,
            "desc": "业务口径: 200 Mbps @ 1500B (~17 Kpps), 64 活跃流 (Zipf)",
        },
        "P2_mixed_typical": {
            "target_pps": 60000,
            "active_flows": 256,
            "zipf_alpha": 1.1,
            "dist": "zipf",
            "pkt_len_mode": "bimodal",
            "clients": 16,
            "desc": "混合典型: 60 Kpps (40% 64B ACK + 60% 1500B), 256 活跃流 (Zipf)",
        },
        "P3_adv_64b_hot": {
            "target_pps": 300000,
            "active_flows": 256,
            "zipf_alpha": 1.2,
            "dist": "zipf",
            "pkt_len_mode": "64b",
            "clients": 16,
            "desc": "对抗口径(热流): 300 Kpps @ 64B, 256 活跃流 (可装入 16KB Cache)",
        },
        "P4_adv_64b_thrash": {
            "target_pps": 300000,
            "active_flows": 2048,
            "zipf_alpha": 0.0,
            "dist": "uniform",
            "pkt_len_mode": "64b",
            "clients": 32,
            "desc": "对抗口径(抖动): 300 Kpps @ 64B, 2048 均匀流 (超出 16KB Cache)",
        },
        "P5_sparse_periodic": {
            "target_pps": 20000,
            "active_flows": 128,
            "zipf_alpha": 1.1,
            "dist": "sparse_mix",
            "pkt_len_mode": "bimodal",
            "clients": 16,
            "desc": "稀疏周期流: 背景流 + 64 条 200ms 周期保活流 (验证 R2-09)",
        },
        "P6_lan_burst_620k": {
            "target_pps": 620000,
            "active_flows": 512,
            "zipf_alpha": 1.1,
            "dist": "zipf",
            "pkt_len_mode": "64b",
            "clients": 32,
            "desc": "LAN 入口突发: 620 Kpps (USB+WiFi+WAN, 验证 R2-06 Policer)",
        },
    }
    if case_name not in configs:
        raise ValueError(f"Unknown case_name: {case_name}")

    cfg = configs[case_name]
    n_flows = cfg["active_flows"]
    pps = cfg["target_pps"]
    dt_us = max(1, int(round(1_000_000 / pps)))

    if cfg["dist"] == "zipf":
        ranks = np.arange(1, n_flows + 1, dtype=np.float64)
        probs = 1.0 / np.power(ranks, cfg["zipf_alpha"])
        probs /= probs.sum()
        flow_ids = rng.choice(n_flows, size=num_packets, p=probs)
    elif cfg["dist"] == "uniform":
        flow_ids = rng.integers(0, n_flows, size=num_packets)
    else:  # sparse_mix
        # 80% hot Zipf flows (0..63), 20% sparse periodic flows (64..127)
        hot_ranks = np.arange(1, 65, dtype=np.float64)
        hot_probs = 1.0 / np.power(hot_ranks, 1.15)
        hot_probs /= hot_probs.sum()
        is_sparse = rng.random(num_packets) < 0.15
        flow_ids = np.where(
            is_sparse,
            rng.integers(64, 128, size=num_packets),
            rng.choice(64, size=num_packets, p=hot_probs),
        )

    directions = (rng.random(num_packets) < 0.75).astype(np.int32)  # 75% DL, 25% UL (Cat.4 150/50)
    if cfg["pkt_len_mode"] == "1500b":
        pkt_lens = np.full(num_packets, 1500, dtype=np.int32)
    elif cfg["pkt_len_mode"] == "64b":
        pkt_lens = np.full(num_packets, 64, dtype=np.int32)
    else:
        pkt_lens = np.where(rng.random(num_packets) < 0.4, 64, 1500)

    events: List[PacketEvent] = []
    ts = 0
    for i in range(num_packets):
        fid = int(flow_ids[i])
        cidx = fid % cfg["clients"]
        d = int(directions[i])
        ts += dt_us
        events.append(
            PacketEvent(
                ts_us=ts,
                src_ip=0xC0A80100 + cidx + 1 if d == 0 else 0x0A100000 + fid,
                dst_ip=0x0A100000 + fid if d == 0 else 0xCB007101,
                src_port=40000 + (fid % 20000) if d == 0 else 443,
                dst_port=443 if d == 0 else 10000 + fid,
                pkt_len=int(pkt_lens[i]),
                flags=0,
                proto=6,
                direction=d,
                ttl=64,
                client_idx=cidx,
                flow_id=fid,
            )
        )

    return events, cfg
