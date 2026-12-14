"""V0.9.4 Modular Traffic & Ingress Framing Models for U380 Virtual Platform.

Provides:
  1. Modular IngressFraming abstraction (currently 'eth_raw'; structured for
     V0.9.5 'rndis' encapsulation/de-framing and 'sdio_agg' aggregation).
  2. Pure-Python PCAP (.pcap) & PCAPNG (.pcapng) reader + PCAP writer with
     automatic LAN/WAN classification, IPv4 TCP/UDP flow synthesis, and
     optional target-Mbps timestamp rescaling.
  3. IMIX mixed packet-size (64 B / 576 B / 1460 B) + Micro-Burst generator.
  4. Large-scale concurrent flow generator (16..1024+ flows, Zipf & Uniform)
     for SW Elephant Cache thrashing and DMA1 pressure evaluation.
  5. 256-bit static-rule bitmask all-collision boundary rule generator.
"""
from __future__ import annotations

import ipaddress
import math
import random
import struct
from dataclasses import dataclass
from pathlib import Path

from bidi_replay import (
    WAN_IP,
    encode_wan_port,
    eth_frame,
    expected_dnat,
    expected_snat,
    ip_u32,
    tcp_packet,
    udp_packet,
)

# Standard PCAP link-layer header types
DLT_EN10MB = 1
DLT_RAW = 101
DLT_LINUX_SLL = 113
DLT_LINUX_SLL2 = 276


@dataclass(frozen=True)
class IngressFraming:
    """Extensible L2/bus framing adapter (hook for V0.9.5 RNDIS & SDIO aggregation)."""
    name: str = "eth_raw"

    def frame_ul(self, l3_ipv4: bytes) -> bytes:
        if self.name == "eth_raw":
            return eth_frame(l3_ipv4)
        raise ValueError(f"Unsupported UL framing mode: {self.name}")

    def frame_dl(self, l3_ipv4: bytes) -> bytes:
        if self.name == "eth_raw":
            return l3_ipv4
        raise ValueError(f"Unsupported DL framing mode: {self.name}")


def static_port_bit(port: int) -> int:
    return ((port ^ (port >> 8)) & 0xFF)


def build_static_rules(count: int, collision_ports: list[int] | None = None) -> list[tuple[int, int, int, int]]:
    """Build up to 16 static port-forwarding rules.
    When collision_ports is provided, generates rules whose 256-bit hash bits
    intentionally collide with the active DL flow WAN ports (without matching
    the actual WAN ports), exercising the worst-case 16-rule miss scan boundary."""
    if count <= 0:
        return []
    if not collision_ports:
        return [(10001 + i, 8001 + i, i % 16, 6) for i in range(count)]

    used_ports = set(collision_ports)
    target_bits = sorted({static_port_bit(p) for p in collision_ports})
    rules: list[tuple[int, int, int, int]] = []
    for i in range(count):
        bit = target_bits[i % len(target_bits)]
        # Find a port in [1024..30000] (outside dynamic range [32768..65535]) with static_port_bit == bit
        chosen = None
        for hi in range(4 + i, 120):
            lo = hi ^ bit
            cand = (hi << 8) | lo
            if 1024 <= cand < 32768 and cand not in used_ports:
                chosen = cand
                used_ports.add(cand)
                break
        if chosen is None:
            chosen = 10001 + i
        rules.append((chosen, 8001 + i, i % 16, 6))
    return rules


def _extract_ipv4_from_link(raw: bytes, linktype: int) -> bytes | None:
    if linktype == DLT_EN10MB:
        if len(raw) < 14:
            return None
        ethertype = struct.unpack("!H", raw[12:14])[0]
        off = 14
        if ethertype == 0x8100 and len(raw) >= 18:
            ethertype = struct.unpack("!H", raw[16:18])[0]
            off = 18
        if ethertype != 0x0800:
            return None
        l3 = raw[off:]
    elif linktype == DLT_RAW:
        l3 = raw
    elif linktype == DLT_LINUX_SLL:
        if len(raw) < 16 or struct.unpack("!H", raw[14:16])[0] != 0x0800:
            return None
        l3 = raw[16:]
    elif linktype == DLT_LINUX_SLL2:
        if len(raw) < 20 or struct.unpack("!H", raw[0:2])[0] != 0x0800:
            return None
        l3 = raw[20:]
    else:
        return None

    if len(l3) < 20:
        return None
    ver_ihl = l3[0]
    if (ver_ihl >> 4) != 4 or (ver_ihl & 0x0F) != 5:
        return None
    tot_len = struct.unpack("!H", l3[2:4])[0]
    if tot_len < 28 or tot_len > len(l3) or tot_len > 1500:
        return None
    return l3[:tot_len]


def read_pcap_or_pcapng(path: Path) -> list[tuple[float, bytes]]:
    """Pure-Python reader for .pcap (us/ns, LE/BE) and .pcapng files.
    Returns list of (relative_timestamp_us, ipv4_l3_bytes)."""
    data = path.read_bytes()
    if len(data) < 24:
        raise ValueError(f"File too small to be PCAP/PCAPNG: {path}")

    magic_le = struct.unpack("<I", data[:4])[0]
    records: list[tuple[float, bytes]] = []

    if magic_le == 0x0A0D0D0A:
        # PCAPNG format
        pos = 0
        endian = "<"
        if_linktypes: list[int] = []
        if_tsresol: list[float] = []
        while pos + 12 <= len(data):
            btype, blen = struct.unpack(endian + "II", data[pos : pos + 8])
            if btype == 0x0A0D0D0A:
                bom = struct.unpack("<I", data[pos + 8 : pos + 12])[0]
                endian = "<" if bom == 0x1A2B3C4D else ">"
                btype, blen = struct.unpack(endian + "II", data[pos : pos + 8])
            if blen < 12 or pos + blen > len(data):
                break
            body = data[pos + 8 : pos + blen - 4]
            if btype == 0x00000001 and len(body) >= 8:
                linktype = struct.unpack(endian + "H", body[:2])[0]
                if_linktypes.append(linktype)
                # Default resolution 10^-6 s (1 us)
                if_tsresol.append(1.0)
            elif btype == 0x00000006 and len(body) >= 20:
                if_id, ts_hi, ts_lo, cap_len, _orig_len = struct.unpack(endian + "IIIII", body[:20])
                pkt_raw = body[20 : 20 + cap_len]
                lt = if_linktypes[if_id] if if_id < len(if_linktypes) else DLT_EN10MB
                ts_us = float((ts_hi << 32) | ts_lo) * (if_tsresol[if_id] if if_id < len(if_tsresol) else 1.0)
                l3 = _extract_ipv4_from_link(pkt_raw, lt)
                if l3 is not None:
                    records.append((ts_us, l3))
            pos += blen
    else:
        # Classic libpcap
        if magic_le == 0xA1B2C3D4:
            endian, subsec_to_us = "<", 1.0
        elif magic_le == 0xD4C3B2A1:
            endian, subsec_to_us = ">", 1.0
        elif magic_le == 0xA1B23C4D:
            endian, subsec_to_us = "<", 1e-3
        elif magic_le == 0x4D3CB2A1:
            endian, subsec_to_us = ">", 1e-3
        else:
            raise ValueError(f"Unrecognized PCAP magic 0x{magic_le:08x} in {path}")

        _magic, _vmaj, _vmin, _tz, _sig, _snap, linktype = struct.unpack(endian + "IHHiIII", data[:24])
        pos = 24
        while pos + 16 <= len(data):
            ts_sec, ts_sub, incl_len, _orig_len = struct.unpack(endian + "IIII", data[pos : pos + 16])
            pos += 16
            if pos + incl_len > len(data):
                break
            pkt_raw = data[pos : pos + incl_len]
            pos += incl_len
            l3 = _extract_ipv4_from_link(pkt_raw, linktype)
            if l3 is not None:
                ts_us = ts_sec * 1e6 + ts_sub * subsec_to_us
                records.append((ts_us, l3))

    if not records:
        raise ValueError(f"No valid IPv4 packets found in {path}")
    t0 = records[0][0]
    return [(max(0.0, t - t0), l3) for t, l3 in records]


def write_pcap(path: Path, records: list[tuple[float, bytes]], linktype: int = DLT_EN10MB) -> None:
    """Write standard little-endian microsecond .pcap file."""
    with path.open("wb") as fh:
        fh.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, linktype))
        for ts_us, raw in records:
            sec = int(ts_us // 1_000_000)
            usec = int(round(ts_us - sec * 1_000_000))
            if usec >= 1_000_000:
                sec += 1
                usec -= 1_000_000
            fh.write(struct.pack("<IIII", sec, usec, len(raw), len(raw)))
            fh.write(raw)


def _rewrite_l3_dst_to_wan(l3: bytes, wan_ip_str: str, wan_port: int) -> bytes:
    """For a captured DL packet whose destination is a LAN IP (e.g. captured on LAN side),
    re-address its destination to (WAN_IP, wan_port) so the NAT dataplane DNATs it back."""
    buf = bytearray(l3)
    proto = buf[9]
    src_ip = str(ipaddress.IPv4Address(bytes(buf[12:16])))
    l4_hdr = bytes(buf[20:])
    sport = struct.unpack("!H", l4_hdr[0:2])[0]
    if proto == 6:
        data_off = ((l4_hdr[12] >> 4) & 0x0F) * 4
        payload = l4_hdr[data_off:]
        flags = l4_hdr[13]
        return tcp_packet(src_ip, sport, wan_ip_str, wan_port, payload, ttl=buf[8], flags=flags)
    if proto == 17:
        payload = l4_hdr[8:]
        return udp_packet(src_ip, sport, wan_ip_str, wan_port, payload, ttl=buf[8])
    return bytes(buf)


def load_pcap_scenario(
    pcap_path: Path,
    lan_cidr: str = "192.168.1.0/24",
    wan_ip: str = WAN_IP,
    target_mbps: float | None = None,
    max_packets: int | None = None,
    static_rule_count: int = 0,
    framing: IngressFraming | None = None,
):
    """Load real or synthetic PCAP/PCAPNG into a verified BidiReplay scenario.
    Supports both LAN-side captures (DL addressed to LAN IP -> auto-readdressed to WAN port)
    and WAN-side captures."""
    framer = framing or IngressFraming("eth_raw")
    lan_net = ipaddress.IPv4Network(lan_cidr, strict=False)
    raw_records = read_pcap_or_pcapng(pcap_path)
    if max_packets is not None and max_packets > 0:
        raw_records = raw_records[:max_packets]

    flow_map: dict[tuple[str, int, str, int, int], tuple[int, int]] = {}
    flows: list[tuple[int, int, str, int, str, int, int]] = []
    lan_clients: set[str] = set()
    staged: list[tuple[str, float, bytes, bytes]] = []

    for ts_us, l3 in raw_records:
        proto = l3[9]
        if proto not in (6, 17):
            continue
        if proto == 6 and len(l3) < 40:
            continue
        if proto == 17 and len(l3) < 28:
            continue
        # Skip TCP control frames (SYN/FIN/RST) from auto-flow creation? Keep them if flow exists,
        # or handle naturally: for clean NAT fast-path replay, only non-control TCP/UDP create flows.
        if proto == 6 and (l3[33] & 0x07) != 0:
            continue
        if l3[8] <= 1:
            continue

        src_ip_obj = ipaddress.IPv4Address(l3[12:16])
        dst_ip_obj = ipaddress.IPv4Address(l3[16:20])
        sport, dport = struct.unpack("!HH", l3[20:24])

        src_is_lan = src_ip_obj in lan_net
        dst_is_lan = dst_ip_obj in lan_net
        if src_is_lan and not dst_is_lan:
            direction = "U"
            lip, lp, rip, rp = str(src_ip_obj), sport, str(dst_ip_obj), dport
        elif dst_is_lan and not src_is_lan:
            direction = "D"
            lip, lp, rip, rp = str(dst_ip_obj), dport, str(src_ip_obj), sport
        else:
            continue

        key = (lip, lp, rip, rp, proto)
        if key not in flow_map:
            if len(flows) >= 4096 or (lip not in lan_clients and len(lan_clients) >= 16):
                continue
            idx = len(flows)
            gen = idx & 3
            flow_map[key] = (idx, gen)
            flows.append((idx, gen, lip, lp, rip, rp, proto))
            lan_clients.add(lip)
        idx, gen = flow_map[key]
        wp = encode_wan_port(idx, gen)

        if direction == "U":
            staged.append(("U", ts_us, framer.frame_ul(l3), expected_snat(l3, wan_ip, wp)))
        else:
            dl_wan_l3 = _rewrite_l3_dst_to_wan(l3, wan_ip, wp)
            staged.append(("D", ts_us, framer.frame_dl(dl_wan_l3), expected_dnat(dl_wan_l3, lip, lp)))

    if not staged:
        raise ValueError(f"No matching LAN<->WAN IPv4 TCP/UDP packets found in {pcap_path} for {lan_cidr}")

    # Optional timestamp rescaling to target aggregate Mbps
    total_l3_bytes = sum(len(exp_l3) for _, _, _, exp_l3 in staged)
    raw_span_us = max(staged[-1][1] - staged[0][1], 1.0)
    scale = 1.0
    if target_mbps is not None and target_mbps > 0:
        desired_span_us = (total_l3_bytes * 8.0) / target_mbps
        if raw_span_us > 1.0:
            scale = desired_span_us / raw_span_us
        else:
            # Uniformly pace by cumulative bytes when timestamps are flat
            scale = 0.0

    packets = []
    expected = []
    cum_bytes = 0
    last_t = 0
    for d, ts_us, raw_frame, exp_l3 in staged:
        if target_mbps is not None and target_mbps > 0 and scale == 0.0:
            t_int = int(round((cum_bytes * 8.0) / target_mbps))
        else:
            t_int = int(round((ts_us - staged[0][1]) * scale))
        t_int = max(last_t, t_int)
        last_t = t_int
        cum_bytes += len(exp_l3)
        packets.append((d, t_int, raw_frame))
        expected.append((d, None, exp_l3))

    static_rules = build_static_rules(static_rule_count)
    meta = {
        "source_pcap": str(pcap_path),
        "framing": framer.name,
        "flows": len(flows),
        "packets": len(packets),
        "total_l3_bytes": total_l3_bytes,
        "mean_l3_bytes": round(total_l3_bytes / len(packets), 1),
        "target_mbps": target_mbps,
    }
    return flows, static_rules, packets, expected, meta


def write_synthetic_imix_pcap(path: Path, total_packets: int = 480, num_flows: int = 16, seed: int = 2026) -> Path:
    """Generate a realistic LAN-side mixed-size TCP/UDP .pcap capture for repeatable CI tests."""
    rng = random.Random(seed)
    sizes = [64, 64, 64, 64, 297, 576, 576, 1460, 1460, 1460]
    flows = []
    for i in range(num_flows):
        proto = 17 if (i % 5 == 4) else 6
        flows.append((f"192.168.1.{10 + (i % 16)}", 40000 + i, f"198.51.100.{10 + (i % 200)}", 443 if proto == 6 else 5353, proto))

    records: list[tuple[float, bytes]] = []
    t_us = 0.0
    for k in range(total_packets):
        lip, lp, rip, rp, proto = flows[k % num_flows]
        sz = sizes[k % len(sizes)]
        is_dl = (k % 3) != 0
        if proto == 6:
            pl = bytes([0x41 + (k % 26)]) * max(0, sz - 40)
            l3 = tcp_packet(rip, rp, lip, lp, pl) if is_dl else tcp_packet(lip, lp, rip, rp, pl)
        else:
            pl = bytes([0x61 + (k % 26)]) * max(0, sz - 28)
            l3 = udp_packet(rip, rp, lip, lp, pl) if is_dl else udp_packet(lip, lp, rip, rp, pl)
        records.append((t_us, eth_frame(l3)))
        # Inter-arrival jitter around 330 Mbps average
        t_us += max(0.5, (sz * 8.0 / 330.0) * rng.uniform(0.6, 1.4))

    write_pcap(path, records, linktype=DLT_EN10MB)
    return path


def build_imix_burst_scenario(
    total_packets: int = 600,
    target_mbps: float = 330.0,
    num_flows: int = 16,
    burst_size: int = 16,
    burst_every: int = 64,
    static_rule_count: int = 16,
    static_collision: bool = False,
    framing: IngressFraming | None = None,
    seed: int = 1337,
):
    """5G NR RedCap IMIX mixed packet-size (40% 64B, 30% 576B, 30% 1460B) + periodic micro-bursts.
    2:1 DL:UL packet mix paced to target_mbps average rate."""
    framer = framing or IngressFraming("eth_raw")
    rng = random.Random(seed)
    flows = [
        (i, i & 3, f"192.168.1.{10 + (i % 16)}", 50000 + i, f"198.51.100.{10 + (i % 200)}", 443, 6)
        for i in range(num_flows)
    ]
    # 40% 64B (TCP ACK), 30% 576B (medium), 30% 1460B (MTU bulk) -> avg ~636 B
    imix_pool = [64, 64, 64, 64, 576, 576, 576, 1460, 1460, 1460]
    dl_wan_ports = [encode_wan_port(i, i & 3) for i in range(num_flows)]
    static_rules = build_static_rules(static_rule_count, dl_wan_ports if static_collision else None)

    packets = []
    expected = []
    cum_bytes = 0
    burst_anchor_us = 0
    in_burst_rem = 0

    for k in range(total_packets):
        idx, gen, lip, lp, rip, rp, _ = flows[k % num_flows]
        wp = encode_wan_port(idx, gen)
        sz = imix_pool[rng.randrange(len(imix_pool))]
        payload = bytes([0x49]) * (sz - 40)

        base_t_us = int(round((cum_bytes * 8.0) / target_mbps))
        if burst_size > 0 and burst_every > 0 and (k % burst_every) == 0 and k > 0:
            in_burst_rem = burst_size
            burst_anchor_us = base_t_us
        if in_burst_rem > 0:
            t_us = burst_anchor_us
            in_burst_rem -= 1
        else:
            t_us = base_t_us

        if (k % 3) == 0:
            l3 = tcp_packet(lip, lp, rip, rp, payload)
            packets.append(("U", t_us, framer.frame_ul(l3)))
            expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
        else:
            l3 = tcp_packet(rip, rp, WAN_IP, wp, payload)
            packets.append(("D", t_us, framer.frame_dl(l3)))
            expected.append(("D", None, expected_dnat(l3, lip, lp)))
        cum_bytes += sz

    meta = {
        "profile": "imix_burst",
        "framing": framer.name,
        "flows": num_flows,
        "packets": total_packets,
        "target_mbps": target_mbps,
        "burst_size": burst_size,
        "burst_every": burst_every,
        "static_rules": len(static_rules),
        "static_collision": static_collision,
        "mean_l3_bytes": round(cum_bytes / max(total_packets, 1), 1),
    }
    return flows, static_rules, packets, expected, meta


def build_flow_scale_scenario(
    num_flows: int = 256,
    total_packets: int = 1200,
    pkt_bytes: int = 297,
    target_mbps: float = 330.0,
    distribution: str = "zipf",
    zipf_s: float = 1.2,
    static_rule_count: int = 16,
    framing: IngressFraming | None = None,
    seed: int = 9400,
):
    """Large concurrent flow table benchmark (up to 4096 flows across 16 LAN clients)
    supporting Zipf (realistic elephant+mice) and Uniform (worst-case SW cache thrashing)."""
    framer = framing or IngressFraming("eth_raw")
    rng = random.Random(seed)
    flows = []
    for i in range(num_flows):
        client_id = i % 16
        lip = f"192.168.1.{10 + client_id}"
        lp = 20000 + (i % 40000)
        rip = f"198.51.{(i // 200) % 250}.{10 + (i % 200)}"
        rp = 443 + (i % 32)
        flows.append((i, i & 3, lip, lp, rip, rp, 6))

    # Build CDF for flow selection
    if distribution == "zipf":
        weights = [1.0 / ((r + 1) ** zipf_s) for r in range(num_flows)]
        total_w = sum(weights)
        cdf = []
        acc = 0.0
        for w in weights:
            acc += w / total_w
            cdf.append(acc)
    elif distribution == "uniform":
        cdf = None
    else:
        raise ValueError(f"Unknown flow distribution: {distribution}")

    l3_payload = b"F" * (pkt_bytes - 40)
    us_per_pkt = (pkt_bytes * 8.0) / target_mbps
    packets = []
    expected = []

    import bisect

    for k in range(total_packets):
        if cdf is not None:
            u = rng.random()
            f_i = min(num_flows - 1, bisect.bisect_left(cdf, u))
        else:
            f_i = rng.randrange(num_flows)
        idx, gen, lip, lp, rip, rp, _ = flows[f_i]
        wp = encode_wan_port(idx, gen)
        t_us = int(round(k * us_per_pkt))
        if (k % 3) == 0:
            l3 = tcp_packet(lip, lp, rip, rp, l3_payload)
            packets.append(("U", t_us, framer.frame_ul(l3)))
            expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
        else:
            l3 = tcp_packet(rip, rp, WAN_IP, wp, l3_payload)
            packets.append(("D", t_us, framer.frame_dl(l3)))
            expected.append(("D", None, expected_dnat(l3, lip, lp)))

    static_rules = build_static_rules(static_rule_count)
    meta = {
        "profile": "flow_scale",
        "distribution": distribution,
        "num_flows": num_flows,
        "packets": total_packets,
        "pkt_bytes": pkt_bytes,
        "target_mbps": target_mbps,
        "static_rules": len(static_rules),
    }
    return flows, static_rules, packets, expected, meta
