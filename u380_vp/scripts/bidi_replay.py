"""V0.9.1 Bidirectional (UL + DL), Static Rule, Protocol Guard & Contention Replay Verification for U380 VP."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
import hashlib
import ipaddress
import json
import re
import socket
import struct
import subprocess
import tempfile
from pathlib import Path

from build_vp import BUILD, build


def ipv4_checksum(data: bytes) -> int:
    if len(data) & 1:
        data += b"\x00"
    total = sum(struct.unpack(f"!{len(data)//2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def tcp_packet(src_ip: str, src_port: int, dst_ip: str, dst_port: int, payload: bytes,
               ttl: int = 64, flags: int = 0x10, data_offset: int = 5,
               seq: int = 1000, ack: int = 2000) -> bytes:
    src = socket.inet_aton(src_ip)
    dst = socket.inet_aton(dst_ip)
    tcp_hdr = struct.pack("!HHIIBBHHH", src_port, dst_port, seq & 0xFFFFFFFF, ack & 0xFFFFFFFF, (data_offset << 4), flags, 65535, 0, 0)
    tcp_len = len(tcp_hdr) + len(payload)
    pseudo = src + dst + struct.pack("!BBH", 0, 6, tcp_len)
    tcsum = ipv4_checksum(pseudo + tcp_hdr + payload)
    tcp_hdr = tcp_hdr[:16] + struct.pack("!H", tcsum) + tcp_hdr[18:]
    ip_hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + tcp_len, 0x1234, 0x4000, ttl, 6, 0, src, dst)
    ip_hdr = ip_hdr[:10] + struct.pack("!H", ipv4_checksum(ip_hdr)) + ip_hdr[12:]
    return ip_hdr + tcp_hdr + payload


def udp_packet(src_ip: str, src_port: int, dst_ip: str, dst_port: int, payload: bytes,
               ttl: int = 64, zero_checksum: bool = False, udp_len_override: int | None = None) -> bytes:
    src = socket.inet_aton(src_ip)
    dst = socket.inet_aton(dst_ip)
    real_ulen = 8 + len(payload)
    hdr_ulen = real_ulen if udp_len_override is None else udp_len_override
    udp_hdr = struct.pack("!HHHH", src_port, dst_port, hdr_ulen, 0)
    if not zero_checksum:
        pseudo = src + dst + struct.pack("!BBH", 0, 17, real_ulen)
        ucsum = ipv4_checksum(pseudo + udp_hdr + payload)
        udp_hdr = struct.pack("!HHHH", src_port, dst_port, hdr_ulen, 0xFFFF if ucsum == 0 else ucsum)
    ip_hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + real_ulen, 0x5678, 0x4000, ttl, 17, 0, src, dst)
    ip_hdr = ip_hdr[:10] + struct.pack("!H", ipv4_checksum(ip_hdr)) + ip_hdr[12:]
    return ip_hdr + udp_hdr + payload


WAN_IP = "203.0.113.10"
PERM13_A = 2653
PERM13_B = 0x15A3
WAN_PORT_BASE = 32768


def encode_wan_port(idx: int, port_gen: int) -> int:
    perm = ((idx * PERM13_A) & 0x1FFF) ^ PERM13_B
    return WAN_PORT_BASE + ((perm << 2) | (port_gen & 3))


def hash_tuple(lan_ip: int, remote_ip: int, lan_port: int, remote_port: int, proto: int, seed: int) -> int:
    def feed(val: int, nbytes: int, s: int) -> int:
        for i in range(nbytes - 1, -1, -1):
            s = ((s ^ ((val >> (8 * i)) & 0xFF)) * 16777619) & 0xFFFFFFFF
        return s
    s = feed(lan_ip, 4, seed)
    s = feed(remote_ip, 4, s)
    s = feed(lan_port, 2, s)
    s = feed(remote_port, 2, s)
    s = feed(proto, 1, s)
    return (s ^ (s >> 16)) & 0xFFFFFFFF


def ul_buckets(lan_ip: int, remote_ip: int, lan_port: int, remote_port: int, proto: int):
    h1 = hash_tuple(lan_ip, remote_ip, lan_port, remote_port, proto, 2166136261)
    h2 = hash_tuple(lan_ip, remote_ip, lan_port, remote_port, proto, 0x9E3779B9)
    return h1 & 0xFFF, h2 & 0xFFF


def ip_u32(s: str) -> int:
    return int(ipaddress.IPv4Address(s))


def eth_frame(l3: bytes) -> bytes:
    return b"\x02\x00\x00\x00\x00\x01\x02\x00\x00\x00\x00\x10\x08\x00" + l3


def expected_snat(l3: bytes, wan_ip: str, wan_port: int) -> bytes:
    buf = bytearray(l3)
    buf[8] -= 1
    buf[12:16] = socket.inet_aton(wan_ip)
    buf[10:12] = b"\x00\x00"
    buf[10:12] = struct.pack("!H", ipv4_checksum(bytes(buf[:20])))
    proto = buf[9]
    if proto == 6:
        buf[20:22] = struct.pack("!H", wan_port)
        buf[36:38] = b"\x00\x00"
        pseudo = buf[12:16] + buf[16:20] + struct.pack("!BBH", 0, 6, len(buf) - 20)
        buf[36:38] = struct.pack("!H", ipv4_checksum(bytes(pseudo) + bytes(buf[20:])))
    else:
        buf[20:22] = struct.pack("!H", wan_port)
        if struct.unpack("!H", buf[26:28])[0] != 0:
            buf[26:28] = b"\x00\x00"
            pseudo = buf[12:16] + buf[16:20] + struct.pack("!BBH", 0, 17, len(buf) - 20)
            csum = ipv4_checksum(bytes(pseudo) + bytes(buf[20:]))
            buf[26:28] = struct.pack("!H", 0xFFFF if csum == 0 else csum)
    return bytes(buf)


def expected_dnat(l3: bytes, lan_ip: str, lan_port: int) -> bytes:
    buf = bytearray(l3)
    buf[8] -= 1
    buf[16:20] = socket.inet_aton(lan_ip)
    buf[10:12] = b"\x00\x00"
    buf[10:12] = struct.pack("!H", ipv4_checksum(bytes(buf[:20])))
    proto = buf[9]
    if proto == 6:
        buf[22:24] = struct.pack("!H", lan_port)
        buf[36:38] = b"\x00\x00"
        pseudo = buf[12:16] + buf[16:20] + struct.pack("!BBH", 0, 6, len(buf) - 20)
        buf[36:38] = struct.pack("!H", ipv4_checksum(bytes(pseudo) + bytes(buf[20:])))
    else:
        buf[22:24] = struct.pack("!H", lan_port)
        if struct.unpack("!H", buf[26:28])[0] != 0:
            buf[26:28] = b"\x00\x00"
            pseudo = buf[12:16] + buf[16:20] + struct.pack("!BBH", 0, 17, len(buf) - 20)
            csum = ipv4_checksum(bytes(pseudo) + bytes(buf[20:]))
            buf[26:28] = struct.pack("!H", 0xFFFF if csum == 0 else csum)
    return bytes(buf)


def find_overflow_flows():
    """Deterministically find 3 flows whose (b1, b2) both land in the same bucket so flow #3 MUST enter UL_SLOT_FLAG_OVERFLOW."""
    lan_ip = ip_u32("192.168.1.12")
    rem_ip = ip_u32("198.51.100.20")
    by_pair = {}
    for rp in range(443, 470):
        for lp in range(10000, 65000):
            b1, b2 = ul_buckets(lan_ip, rem_ip, lp, rp, 6)
            if b1 == b2:
                lst = by_pair.setdefault(b1, [])
                lst.append((lan_ip, rem_ip, lp, rp, 6))
                if len(lst) == 3:
                    return lst
    raise RuntimeError("Could not find 3 self-colliding flows")


def build_smoke_scenario():
    flows = []
    # Flow 0: TCP normal UL + DL (client 0 = 192.168.1.12)
    flows.append((10, 1, "192.168.1.12", 51000, "198.51.100.10", 443, 6))
    # Flow 1: UDP normal UL + DL (client 1 = 192.168.1.13)
    flows.append((25, 2, "192.168.1.13", 52000, "198.51.100.11", 5353, 17))
    # Flows 2,3,4: Guaranteed 2-Choice Overflow Chain
    ovf = find_overflow_flows()
    for k, (lip, rip, lp, rp, proto) in enumerate(ovf):
        flows.append((100 + k, k & 3, str(ipaddress.IPv4Address(lip)), lp,
                      str(ipaddress.IPv4Address(rip)), rp, proto))

    # Static port-forwarding rules: low port 8080 + high port 45000 (must override dynamic 15-bit range)
    static_rules = [(8080, 8080, 0, 6), (45000, 8443, 1, 6)]

    wan_port_0 = encode_wan_port(10, 1)
    wan_port_1 = encode_wan_port(25, 2)
    wan_port_0_badgen = encode_wan_port(10, 2)
    wan_port_ovf = encode_wan_port(102, 2)

    packets = []
    expected = []

    def add_ul(t_us, l3, act, out_l3):
        packets.append(("U", t_us, eth_frame(l3)))
        expected.append(("U", act, out_l3))

    def add_dl(t_us, l3, act, out_l3):
        packets.append(("D", t_us, l3))
        expected.append(("D", act, out_l3))

    # 1. UL TCP cold -> DMA_HIT
    p1 = tcp_packet("192.168.1.12", 51000, "198.51.100.10", 443, b"A" * 260)
    add_ul(0, p1, "DMA_HIT", expected_snat(p1, WAN_IP, wan_port_0))
    # 2. DL TCP same flow -> DL_DMA_HIT
    p2 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"B" * 260)
    add_dl(20, p2, "DL_DMA_HIT", expected_dnat(p2, "192.168.1.12", 51000))
    # 3. DL TCP same flow again -> DL_CACHE_HIT
    p3 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"C" * 260)
    add_dl(40, p3, "DL_CACHE_HIT", expected_dnat(p3, "192.168.1.12", 51000))
    # 4. UL UDP nonzero csum -> DMA_HIT
    p4 = udp_packet("192.168.1.13", 52000, "198.51.100.11", 5353, b"U" * 80)
    add_ul(60, p4, "DMA_HIT", expected_snat(p4, WAN_IP, wan_port_1))
    # 5. DL UDP zero csum -> preserved zero csum
    p5 = udp_packet("198.51.100.11", 5353, WAN_IP, wan_port_1, b"D" * 80, zero_checksum=True)
    add_dl(80, p5, "DL_DMA_HIT", expected_dnat(p5, "192.168.1.13", 52000))
    # 6. UL Overflow Chain flow -> OVERFLOW_DMA_HIT
    _, _, ovf_lp, ovf_rp, _ = ovf[2]
    p6 = tcp_packet("192.168.1.12", ovf_lp, "198.51.100.20", ovf_rp, b"O" * 260)
    add_ul(100, p6, "OVERFLOW_DMA_HIT", expected_snat(p6, WAN_IP, wan_port_ovf))
    # 7. DL Overflow flow -> O(1) port decode
    p7 = tcp_packet("198.51.100.20", ovf_rp, WAN_IP, wan_port_ovf, b"R" * 260)
    add_dl(120, p7, "DL_DMA_HIT", expected_dnat(p7, "192.168.1.12", ovf_lp))
    # 8. DL PUNT_PORT_RANGE (unmapped dst_port = 80 < 32768)
    p8 = tcp_packet("198.51.100.10", 443, WAN_IP, 80, b"X" * 40)
    add_dl(140, p8, "PUNT_PORT_RANGE", b"")
    # 9. DL PUNT_PORT_GEN (valid idx 10, wrong port_gen 2 != 1)
    p9 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0_badgen, b"Y" * 40)
    add_dl(160, p9, "PUNT_PORT_GEN", b"")
    # 10. DL PUNT_TTL (TTL = 1)
    p10 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"Z" * 40, ttl=1)
    add_dl(180, p10, "PUNT_TTL", b"")
    # 11. V0.9.1 Boundary: DL invalid TCP data_offset (3 -> 12B < 20B) -> PUNT_HEADER
    p11 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"T" * 40, data_offset=3)
    add_dl(200, p11, "PUNT_HEADER", b"")
    # 12. V0.9.1 Boundary: DL UDP length mismatch (hdr_ulen != ip_len - 20) -> PUNT_HEADER
    p12 = udp_packet("198.51.100.11", 5353, WAN_IP, wan_port_1, b"M" * 40, udp_len_override=20)
    add_dl(220, p12, "PUNT_HEADER", b"")
    # 13. V0.9.1 Boundary: DL Static Port-Forwarding Rule low port (WAN TCP:8080 -> Client 0:8080) -> DL_STATIC_HIT
    p13 = tcp_packet("198.51.100.55", 54321, WAN_IP, 8080, b"S" * 64)
    add_dl(240, p13, "DL_STATIC_HIT", expected_dnat(p13, "192.168.1.12", 8080))
    # 14. V0.9.1 Patch 2: DL Static Port-Forwarding Rule high port (WAN TCP:45000 -> Client 1:8443) -> DL_STATIC_HIT
    p14 = tcp_packet("198.51.100.56", 54322, WAN_IP, 45000, b"H" * 64)
    add_dl(260, p14, "DL_STATIC_HIT", expected_dnat(p14, "192.168.1.13", 8443))
    # 15. V0.9.2 Patch 1: DL wrong WAN dst IP (203.0.113.99 != WAN_IP) -> PUNT_HEADER
    p15 = tcp_packet("198.51.100.10", 443, "203.0.113.99", wan_port_0, b"W" * 40)
    add_dl(280, p15, "PUNT_HEADER", b"")

    return flows, static_rules, packets, expected


def build_redcap_330_scenario(total_packets=3000):
    """5G NR RedCap bidirectional peak: DL 220 Mbps + UL 110 Mbps = 330 Mbps (2:1 DL:UL ratio, 16 clients/flows)."""
    flows = []
    for i in range(16):
        flows.append((i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6))

    l3_payload = b"R" * 1420  # 1460 B L3
    us_per_pkt = (1460 * 8) / 330.0
    packets = []
    expected = []
    for k in range(total_packets):
        f = flows[k % 16]
        idx, gen, lip, lp, rip, rp, _ = f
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
    return flows, [], packets, expected


def build_contention_scenario(total_packets=120):
    """Simultaneous UL/DL burst arrivals forcing DTD backpressure, queueing, and DL preemption."""
    flows = []
    for i in range(16):
        flows.append((i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6))

    l3_payload = b"C" * 1420
    packets = []
    expected = []
    # Inject bursts of simultaneous UL+DL packets every 4 us (far faster than DTD 15 us service!)
    for k in range(total_packets):
        f = flows[k % 16]
        idx, gen, lip, lp, rip, rp, _ = f
        wp = encode_wan_port(idx, gen)
        t_us = (k // 4) * 4  # 4 packets arrive at the exact same timestamp!
        if (k % 2) == 0:
            l3 = tcp_packet(lip, lp, rip, rp, l3_payload)
            packets.append(("U", t_us, eth_frame(l3)))
            expected.append(("U", None, expected_snat(l3, WAN_IP, wp)))
        else:
            l3 = tcp_packet(rip, rp, WAN_IP, wp, l3_payload)
            packets.append(("D", t_us, l3))
            expected.append(("D", None, expected_dnat(l3, lip, lp)))
    return flows, [], packets, expected


def run_once(vp: Path, folder: Path, flows, static_rules, packets, expected,
             n22_mhz: float, dtd_us: float, dtd_depth: int, tag: str):
    in_path = folder / f"bidi_{tag}.in"
    with in_path.open("w", encoding="utf-8") as fh:
        fh.write(f"{ip_u32(WAN_IP)} {len(flows)} {len(static_rules)}\n")
        for idx, gen, lip, lp, rip, rp, proto in flows:
            fh.write(f"{idx} {gen} {ip_u32(lip)} {lp} {ip_u32(rip)} {rp} {proto}\n")
        for wp, lp, cidx, proto in static_rules:
            fh.write(f"{wp} {lp} {cidx} {proto}\n")
        for d, t_us, raw in packets:
            fh.write(f"{d} {t_us} {raw.hex()}\n")

    res_path = folder / f"bidi_packets_{tag}.tsv"
    trace_path = folder / f"u380_trace_{tag}.json"
    cmd = [
        str(vp), "--bidi-replay", str(in_path), "--results-out", str(res_path),
        "--trace-out", str(trace_path), "--n22-mhz", str(n22_mhz),
        "--dtd-us", str(dtd_us), "--dtd-depth", str(dtd_depth),
    ]
    proc = subprocess.run(cmd, check=True, cwd=folder, capture_output=True, text=True)
    m = re.search(r"dtd_events=(\d+)\s+n45_events=(\d+)\s+dl_preemptions=(\d+)", proc.stdout)
    dtd_events = int(m.group(1)) if m else 0
    n45_events = int(m.group(2)) if m else 0
    dl_preemptions = int(m.group(3)) if m else 0

    raw_tsv = res_path.read_bytes()
    tsv_sha256 = hashlib.sha256(raw_tsv).hexdigest()
    lines = raw_tsv.decode("utf-8").splitlines()
    assert len(lines) - 1 == len(expected), f"Row count mismatch: {len(lines)-1} vs {len(expected)}"

    actions = {}
    ul_bytes = dl_bytes = 0
    ul_lat = []
    dl_lat = []
    max_queue_us = 0.0
    max_dtd_us = 0.0
    ovf_hits = 0
    last_end = 0.0
    for i, line in enumerate(lines[1:]):
        cols = line.split("\t")
        d, arr, st, end, act, d1, d2, ovf, l3_hex = cols[:9]
        q_us = float(cols[9]) if len(cols) > 9 else 0.0
        dtd_w = float(cols[10]) if len(cols) > 10 else 0.0
        max_queue_us = max(max_queue_us, q_us)
        max_dtd_us = max(max_dtd_us, dtd_w)
        exp_d, exp_act, exp_l3 = expected[i]
        if d != exp_d:
            raise ValueError(f"Packet {i}: dir mismatch {d} != {exp_d}")
        if exp_act is not None and act != exp_act:
            raise ValueError(f"Packet {i}: action mismatch {act} != {exp_act}")
        got_l3 = bytes.fromhex(l3_hex) if l3_hex else b""
        if got_l3 != exp_l3:
            raise ValueError(f"Packet {i} ({d}/{act}): L3 byte mismatch (got {len(got_l3)} B vs exp {len(exp_l3)} B)")
        actions[act] = actions.get(act, 0) + 1
        ovf_hits += int(ovf)
        lat = float(end) - float(arr)
        last_end = max(last_end, float(end))
        if d == "U":
            ul_bytes += len(got_l3)
            ul_lat.append(lat)
        else:
            dl_bytes += len(got_l3)
            dl_lat.append(lat)

    ul_lat.sort()
    dl_lat.sort()
    return {
        "verified_packets": len(expected),
        "actions": actions,
        "overflow_hits": ovf_hits,
        "dtd_events": dtd_events,
        "n45_events": n45_events,
        "dl_preemptions": dl_preemptions,
        "max_queue_us": round(max_queue_us, 3),
        "max_dtd_us": round(max_dtd_us, 3),
        "ul_bytes": ul_bytes,
        "dl_bytes": dl_bytes,
        "elapsed_us": round(last_end, 3),
        "ul_mbps": round((ul_bytes * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "dl_mbps": round((dl_bytes * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "total_mbps": round(((ul_bytes + dl_bytes) * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "ul_p99_us": round(ul_lat[int(0.99 * (len(ul_lat) - 1))], 3) if ul_lat else 0.0,
        "dl_p99_us": round(dl_lat[int(0.99 * (len(dl_lat) - 1))], 3) if dl_lat else 0.0,
        "tsv_sha256": tsv_sha256,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["smoke", "redcap330", "contention"], default="smoke")
    parser.add_argument("--packets", type=int, default=3000)
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--dtd-us", type=float, default=3.0)
    parser.add_argument("--dtd-depth", type=int, default=2)
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix=f"bidi-{args.mode}-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    vp = args.vp.resolve() if args.vp else build()

    if args.mode == "smoke":
        flows, static_rules, packets, expected = build_smoke_scenario()
    elif args.mode == "redcap330":
        flows, static_rules, packets, expected = build_redcap_330_scenario(args.packets)
    else:
        flows, static_rules, packets, expected = build_contention_scenario(min(args.packets, 120))

    report = run_once(vp, folder, flows, static_rules, packets, expected,
                      args.n22_mhz, args.dtd_us, args.dtd_depth, args.mode)
    report["mode"] = args.mode

    if args.mode == "contention":
        # Verify DTD/depth sensitivity: 15 us + depth 1 MUST diverge in timing and trigger real backpressure/preemption
        stress = run_once(vp, folder, flows, static_rules, packets, expected,
                          args.n22_mhz, 15.0, 1, "contention_dtd15_d1")
        if stress["tsv_sha256"] == report["tsv_sha256"]:
            raise RuntimeError("Contention sensitivity check FAILED: changing DTD/depth did not affect TSV!")
        if stress["dtd_events"] == 0 or stress["n45_events"] == 0:
            raise RuntimeError("Contention check FAILED: DTD/N45 chain was bypassed!")
        if stress["max_queue_us"] <= 0.0 or stress["dl_preemptions"] == 0:
            raise RuntimeError("Contention check FAILED: expected real queueing and DL preemption under backpressure!")
        report["dtd15_depth1_stress"] = stress

        # V0.9.1 Patch 2: Depth-65 UL/DL HyperRAM pool non-overlap regression (65 UL at t=0 + 1 DL at t=150 us)
        ov_flows = [(0, 1, "192.168.1.12", 50000, "198.51.100.10", 443, 6)]
        wp0 = encode_wan_port(0, 1)
        ov_pkts, ov_exp = [], []
        for k in range(65):
            ul_l3 = tcp_packet("192.168.1.12", 50000, "198.51.100.10", 443, bytes([0x41 + (k % 26)]) * 200)
            ov_pkts.append(("U", 0, eth_frame(ul_l3)))
            ov_exp.append(("U", None, expected_snat(ul_l3, WAN_IP, wp0)))
        dl_l3 = tcp_packet("198.51.100.10", 443, WAN_IP, wp0, b"D" * 200)
        ov_pkts.append(("D", 150, dl_l3))
        ov_exp.append(("D", None, expected_dnat(dl_l3, "192.168.1.12", 50000)))
        d65 = run_once(vp, folder, ov_flows, [], ov_pkts, ov_exp,
                       args.n22_mhz, 3.0, 65, "depth65_no_overlap")
        report["depth65_no_overlap"] = d65

    (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS [{args.mode}] {report['verified_packets']} packets "
          f"(UL {report['ul_bytes']} B + DL {report['dl_bytes']} B, "
          f"dtd={report['dtd_events']}, n45={report['n45_events']}, "
          f"dl_preempt={report['dl_preemptions']}, max_q={report['max_queue_us']} us) byte-verified!")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
