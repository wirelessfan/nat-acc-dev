"""V0.9 Bidirectional (UL + DL) & 2-Choice Overflow Chain Replay Verification for U380 VP."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
import ipaddress
import json
import socket
import struct
import subprocess
import sys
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


def tcp_packet(src_ip: str, src_port: int, dst_ip: str, dst_port: int, payload: bytes, ttl: int = 64, flags: int = 0x10) -> bytes:
    src = socket.inet_aton(src_ip)
    dst = socket.inet_aton(dst_ip)
    tcp_hdr = struct.pack("!HHIIBBHHH", src_port, dst_port, 1000, 2000, 0x50, flags, 65535, 0, 0)
    tcp_len = len(tcp_hdr) + len(payload)
    pseudo = src + dst + struct.pack("!BBH", 0, 6, tcp_len)
    tcsum = ipv4_checksum(pseudo + tcp_hdr + payload)
    tcp_hdr = tcp_hdr[:16] + struct.pack("!H", tcsum) + tcp_hdr[18:]
    ip_hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + tcp_len, 0x1234, 0x4000, ttl, 6, 0, src, dst)
    ip_hdr = ip_hdr[:10] + struct.pack("!H", ipv4_checksum(ip_hdr)) + ip_hdr[12:]
    return ip_hdr + tcp_hdr + payload


def udp_packet(src_ip: str, src_port: int, dst_ip: str, dst_port: int, payload: bytes, ttl: int = 64, zero_checksum: bool = False) -> bytes:
    src = socket.inet_aton(src_ip)
    dst = socket.inet_aton(dst_ip)
    ulen = 8 + len(payload)
    udp_hdr = struct.pack("!HHHH", src_port, dst_port, ulen, 0)
    if not zero_checksum:
        pseudo = src + dst + struct.pack("!BBH", 0, 17, ulen)
        ucsum = ipv4_checksum(pseudo + udp_hdr + payload)
        udp_hdr = struct.pack("!HHHH", src_port, dst_port, ulen, 0xFFFF if ucsum == 0 else ucsum)
    ip_hdr = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + ulen, 0x5678, 0x4000, ttl, 17, 0, src, dst)
    ip_hdr = ip_hdr[:10] + struct.pack("!H", ipv4_checksum(ip_hdr)) + ip_hdr[12:]
    return ip_hdr + udp_hdr + payload

WAN_IP = "203.0.113.10"
LAN_IP_BASE = "192.168.1."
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
    buf[8] -= 1  # TTL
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
    buf[8] -= 1  # TTL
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
    # Flow 0: TCP normal UL + DL
    flows.append((10, 1, "192.168.1.12", 51000, "198.51.100.10", 443, 6))
    # Flow 1: UDP normal UL + DL (nonzero csum + zero csum)
    flows.append((25, 2, "192.168.1.13", 52000, "198.51.100.11", 5353, 17))
    # Flows 2,3,4: Guaranteed 2-Choice Overflow Chain (3rd flow MUST hit UL_SLOT_FLAG_OVERFLOW!)
    ovf = find_overflow_flows()
    for k, (lip, rip, lp, rp, proto) in enumerate(ovf):
        flows.append((100 + k, k & 3, str(ipaddress.IPv4Address(lip)), lp,
                      str(ipaddress.IPv4Address(rip)), rp, proto))

    wan_port_0 = encode_wan_port(10, 1)
    wan_port_1 = encode_wan_port(25, 2)
    wan_port_0_badgen = encode_wan_port(10, 2)  # wrong port_gen!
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
    # 2. DL TCP same flow -> warm in SW Cache (or promoted on #2) -> DL_DMA_HIT / DL_CACHE_HIT
    p2 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"B" * 260)
    add_dl(20, p2, "DL_DMA_HIT", expected_dnat(p2, "192.168.1.12", 51000))
    # 3. DL TCP same flow again -> MUST be DL_CACHE_HIT (shared UL+DL SW Elephant Cache!)
    p3 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"C" * 260)
    add_dl(40, p3, "DL_CACHE_HIT", expected_dnat(p3, "192.168.1.12", 51000))
    # 4. UL UDP nonzero csum -> DMA_HIT
    p4 = udp_packet("192.168.1.13", 52000, "198.51.100.11", 5353, b"U" * 80)
    add_ul(60, p4, "DMA_HIT", expected_snat(p4, WAN_IP, wan_port_1))
    # 5. DL UDP zero csum -> preserved zero csum!
    p5 = udp_packet("198.51.100.11", 5353, WAN_IP, wan_port_1, b"D" * 80, zero_checksum=True)
    add_dl(80, p5, "DL_DMA_HIT", expected_dnat(p5, "192.168.1.13", 52000))
    # 6. UL Overflow Chain flow (index 102, 3rd flow in bucket 0x123) -> OVERFLOW_DMA_HIT!
    _, _, ovf_lp, ovf_rp, _ = ovf[2]
    p6 = tcp_packet("192.168.1.12", ovf_lp, "198.51.100.20", ovf_rp, b"O" * 260)
    add_ul(100, p6, "OVERFLOW_DMA_HIT", expected_snat(p6, WAN_IP, wan_port_ovf))
    # 7. DL Overflow flow -> O(1) port decode hits directly without touching UL overflow chain!
    p7 = tcp_packet("198.51.100.20", ovf_rp, WAN_IP, wan_port_ovf, b"R" * 260)
    add_dl(120, p7, "DL_DMA_HIT", expected_dnat(p7, "192.168.1.12", ovf_lp))
    # 8. DL PUNT_PORT_RANGE (dst_port = 80 < 32768)
    p8 = tcp_packet("198.51.100.10", 443, WAN_IP, 80, b"X" * 40)
    add_dl(140, p8, "PUNT_PORT_RANGE", b"")
    # 9. DL PUNT_PORT_GEN (valid idx 10, wrong port_gen 2 != 1)
    p9 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0_badgen, b"Y" * 40)
    add_dl(160, p9, "PUNT_PORT_GEN", b"")
    # 10. DL PUNT_TTL (TTL = 1)
    p10 = tcp_packet("198.51.100.10", 443, WAN_IP, wan_port_0, b"Z" * 40, ttl=1)
    add_dl(180, p10, "PUNT_TTL", b"")

    return flows, packets, expected


def build_redcap_330_scenario(total_packets=3000):
    """5G NR RedCap bidirectional peak: DL 220 Mbps + UL 110 Mbps = 330 Mbps (2:1 DL:UL ratio, 16 clients/flows)."""
    flows = []
    for i in range(16):
        flows.append((i, i & 3, f"192.168.1.{10 + i}", 50000 + i, f"198.51.100.{10 + i}", 443, 6))

    # 1460B L3 packet (~1500B wire) -> at 330 Mbps = 41.25 MB/s -> ~35.4 us per packet (2 DL + 1 UL every ~106 us)
    l3_payload = b"R" * 1420  # 20 + 20 + 1420 = 1460 B L3
    us_per_pkt = (1460 * 8) / 330.0  # ~35.39 us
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
    return flows, packets, expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["smoke", "redcap330"], default="smoke")
    parser.add_argument("--packets", type=int, default=3000)
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix=f"bidi-{args.mode}-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    vp = args.vp.resolve() if args.vp else build()

    if args.mode == "smoke":
        flows, packets, expected = build_smoke_scenario()
    else:
        flows, packets, expected = build_redcap_330_scenario(args.packets)

    in_path = folder / "bidi.in"
    with in_path.open("w", encoding="utf-8") as fh:
        fh.write(f"{ip_u32(WAN_IP)} {len(flows)} 0\n")
        for idx, gen, lip, lp, rip, rp, proto in flows:
            fh.write(f"{idx} {gen} {ip_u32(lip)} {lp} {ip_u32(rip)} {rp} {proto}\n")
        for d, t_us, raw in packets:
            fh.write(f"{d} {t_us} {raw.hex()}\n")

    res_path = folder / "bidi_packets.tsv"
    trace_path = folder / "u380_trace.json"
    cmd = [str(vp), "--bidi-replay", str(in_path), "--results-out", str(res_path),
           "--trace-out", str(trace_path), "--n22-mhz", str(args.n22_mhz)]
    subprocess.run(cmd, check=True, cwd=folder)

    lines = res_path.read_text(encoding="utf-8").splitlines()
    assert len(lines) - 1 == len(expected), f"Row count mismatch: {len(lines)-1} vs {len(expected)}"

    actions = {}
    ul_bytes = dl_bytes = 0
    ul_lat = []
    dl_lat = []
    ovf_hits = 0
    last_end = 0.0
    for i, line in enumerate(lines[1:]):
        cols = line.split("\t")
        d, arr, st, end, act, d1, d2, ovf, l3_hex = cols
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
    report = {
        "mode": args.mode,
        "verified_packets": len(expected),
        "actions": actions,
        "overflow_hits": ovf_hits,
        "ul_bytes": ul_bytes,
        "dl_bytes": dl_bytes,
        "elapsed_us": round(last_end, 3),
        "ul_mbps": round((ul_bytes * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "dl_mbps": round((dl_bytes * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "total_mbps": round(((ul_bytes + dl_bytes) * 8.0) / last_end, 3) if last_end > 0 else 0.0,
        "ul_p99_us": round(ul_lat[int(0.99 * (len(ul_lat) - 1))], 3) if ul_lat else 0.0,
        "dl_p99_us": round(dl_lat[int(0.99 * (len(dl_lat) - 1))], 3) if dl_lat else 0.0,
    }
    (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS [{args.mode}] {len(expected)} packets (UL {ul_bytes} B + DL {dl_bytes} B, overflow_hits={ovf_hits}) byte-verified!")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
