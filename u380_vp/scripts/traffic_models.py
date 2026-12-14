"""V0.9.4 Modular Traffic & Ingress Framing Models for U380 Virtual Platform.

Provides:
  1. Modular IngressFraming abstraction (currently 'eth_raw'; structured for
     V0.9.5 'rndis' encapsulation/de-framing and 'sdio_agg' aggregation).
  2. Pure-Python PCAP (.pcap) & PCAPNG (.pcapng) reader + PCAP/PCAPNG writers
     with full IDB if_tsresol/if_tsoffset support, lossless RFC 1624 DL
     re-addressing (preserving TCP options, seq/ack/window, IP ID/TOS, and
     UDP zero checksum), and optional target-Mbps timestamp rescaling.
  3. IMIX mixed packet-size (64 B / 576 B / 1460 B) + Micro-Burst generator.
  4. Large-scale concurrent flow generator (16..1024+ flows, Zipf & Uniform)
     with optional warmup and touched-flow telemetry.
  5. 256-bit static-rule bitmask all-collision boundary rule generator.
"""
from __future__ import annotations

import bisect
import ipaddress
import random
import socket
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
    ipv4_checksum,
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


def _rfc1624_add(old_csum: int, old_val: int, new_val: int) -> int:
    s = ((~old_csum) & 0xFFFF) + ((~old_val) & 0xFFFF) + (new_val & 0xFFFF)
    s = (s & 0xFFFF) + (s >> 16)
    s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


def _rfc1624_u32(csum: int, old_v: int, new_v: int) -> int:
    csum = _rfc1624_add(csum, (old_v >> 16) & 0xFFFF, (new_v >> 16) & 0xFFFF)
    return _rfc1624_add(csum, old_v & 0xFFFF, new_v & 0xFFFF)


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


def _parse_idb_options(opts: bytes, endian: str) -> tuple[float, float]:
    """Parse PCAPNG IDB options for if_tsresol (code 9) and if_tsoffset (code 14).
    Returns (tick_to_us, offset_us). Default resolution per spec is 10^-6 s (1.0 us)."""
    tick_to_us = 1.0
    offset_us = 0.0
    pos = 0
    while pos + 4 <= len(opts):
        opt_code, opt_len = struct.unpack(endian + "HH", opts[pos : pos + 4])
        pos += 4
        if opt_code == 0:  # opt_endofopt
            break
        if pos + opt_len > len(opts):
            break
        val = opts[pos : pos + opt_len]
        if opt_code == 9 and opt_len >= 1:  # if_tsresol
            b = val[0]
            if (b & 0x80) == 0:
                tick_to_us = 1e6 * (10.0 ** (-b))
            else:
                tick_to_us = 1e6 * (2.0 ** (-(b & 0x7F)))
        elif opt_code == 14 and opt_len >= 8:  # if_tsoffset (signed int64 seconds)
            offset_us = float(struct.unpack(endian + "q", val[:8])[0]) * 1e6
        pos += (opt_len + 3) & ~3
    return tick_to_us, offset_us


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
        if_tsoffset: list[float] = []
        while pos + 12 <= len(data):
            btype, blen = struct.unpack(endian + "II", data[pos : pos + 8])
            if btype == 0x0A0D0D0A:
                bom = struct.unpack("<I", data[pos + 8 : pos + 12])[0]
                endian = "<" if bom == 0x1A2B3C4D else ">"
                btype, blen = struct.unpack(endian + "II", data[pos : pos + 8])
                if_linktypes = []
                if_tsresol = []
                if_tsoffset = []
            if blen < 12 or pos + blen > len(data):
                break
            body = data[pos + 8 : pos + blen - 4]
            if btype == 0x00000001 and len(body) >= 8:
                linktype = struct.unpack(endian + "H", body[:2])[0]
                tick_to_us, offset_us = _parse_idb_options(body[8:], endian)
                if_linktypes.append(linktype)
                if_tsresol.append(tick_to_us)
                if_tsoffset.append(offset_us)
            elif btype == 0x00000006 and len(body) >= 20:
                if_id, ts_hi, ts_lo, cap_len, _orig_len = struct.unpack(endian + "IIIII", body[:20])
                pkt_raw = body[20 : 20 + cap_len]
                lt = if_linktypes[if_id] if if_id < len(if_linktypes) else DLT_EN10MB
                tick_us = if_tsresol[if_id] if if_id < len(if_tsresol) else 1.0
                off_us = if_tsoffset[if_id] if if_id < len(if_tsoffset) else 0.0
                ts_us = off_us + float((ts_hi << 32) | ts_lo) * tick_us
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


def _pcapng_block(btype: int, body: bytes) -> bytes:
    pad = (-len(body)) & 3
    blen = 12 + len(body) + pad
    return struct.pack("<II", btype, blen) + body + (b"\x00" * pad) + struct.pack("<I", blen)


def write_pcapng(
    path: Path,
    records: list[tuple[float, bytes]],
    linktype: int = DLT_EN10MB,
    tsresol_byte: int = 6,
) -> None:
    """Write a standard little-endian .pcapng file with explicit IDB if_tsresol option."""
    shb_body = struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1)
    if (tsresol_byte & 0x80) == 0:
        ticks_per_us = (10.0 ** tsresol_byte) / 1e6
    else:
        ticks_per_us = (2.0 ** (tsresol_byte & 0x7F)) / 1e6
    idb_opts = struct.pack("<HHB3xHH", 9, 1, tsresol_byte, 0, 0)
    idb_body = struct.pack("<HHI", linktype, 0, 65535) + idb_opts
    with path.open("wb") as fh:
        fh.write(_pcapng_block(0x0A0D0D0A, shb_body))
        fh.write(_pcapng_block(0x00000001, idb_body))
        for ts_us, raw in records:
            ticks = int(round(ts_us * ticks_per_us))
            ts_hi = (ticks >> 32) & 0xFFFFFFFF
            ts_lo = ticks & 0xFFFFFFFF
            epb_body = struct.pack("<IIIII", 0, ts_hi, ts_lo, len(raw), len(raw)) + raw
            fh.write(_pcapng_block(0x00000006, epb_body))


def _rewrite_l3_dst_to_wan(l3: bytes, wan_ip_str: str, wan_port: int) -> bytes:
    """Losslessly re-address a LAN-side captured DL packet's destination to (WAN_IP, wan_port)
    in-place using RFC 1624 incremental checksums. Preserves all IP fields (ID, DSCP, flags),
    all TCP options/seq/ack/window/urg, and UDP zero-checksum (RFC 768)."""
    buf = bytearray(l3)
    ihl = (buf[0] & 0x0F) * 4
    proto = buf[9]
    old_dst_ip = struct.unpack("!I", buf[16:20])[0]
    new_dst_ip = ip_u32(wan_ip_str)
    buf[16:20] = struct.pack("!I", new_dst_ip)

    ip_csum = struct.unpack("!H", buf[10:12])[0]
    ip_csum = _rfc1624_u32(ip_csum, old_dst_ip, new_dst_ip)
    buf[10:12] = struct.pack("!H", ip_csum)

    old_dport = struct.unpack("!H", buf[ihl + 2 : ihl + 4])[0]
    buf[ihl + 2 : ihl + 4] = struct.pack("!H", wan_port)

    if proto == 6:
        tcp_csum = struct.unpack("!H", buf[ihl + 16 : ihl + 18])[0]
        tcp_csum = _rfc1624_u32(tcp_csum, old_dst_ip, new_dst_ip)
        tcp_csum = _rfc1624_add(tcp_csum, old_dport, wan_port)
        buf[ihl + 16 : ihl + 18] = struct.pack("!H", tcp_csum)
    elif proto == 17:
        udp_csum = struct.unpack("!H", buf[ihl + 6 : ihl + 8])[0]
        if udp_csum != 0:
            udp_csum = _rfc1624_u32(udp_csum, old_dst_ip, new_dst_ip)
            udp_csum = _rfc1624_add(udp_csum, old_dport, wan_port)
            if udp_csum == 0:
                udp_csum = 0xFFFF
            buf[ihl + 6 : ihl + 8] = struct.pack("!H", udp_csum)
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
    Select IPv4 packets with a 20-byte header and one LAN endpoint. Re-address
    LAN-side DL captures to the WAN port using RFC 1624 checksum updates."""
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
        # For fast-path NAT replay, select established TCP data/ACK frames ((flags & 0x17) == 0x10)
        if proto == 6 and (l3[33] & 0x17) != 0x10:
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
            if len(dl_wan_l3) != len(l3):
                raise ValueError(f"DL rewrite changed L3 length: {len(l3)} -> {len(dl_wan_l3)}")
            exp_dl_l3 = expected_dnat(dl_wan_l3, lip, lp)
            # Verify lossless preservation of TCP options/seq/ack/payload and UDP zero-checksum
            if proto == 6:
                if exp_dl_l3[20:36] != l3[20:36] or exp_dl_l3[38:] != l3[38:]:
                    raise ValueError("DL TCP rewrite corrupted header fields, options, or payload")
            elif proto == 17:
                orig_ucsum = struct.unpack("!H", l3[26:28])[0]
                if orig_ucsum == 0 and struct.unpack("!H", dl_wan_l3[26:28])[0] != 0:
                    raise ValueError("DL UDP rewrite corrupted RFC 768 zero checksum")
                if exp_dl_l3[28:] != l3[28:]:
                    raise ValueError("DL UDP rewrite corrupted payload")
            staged.append(("D", ts_us, framer.frame_dl(dl_wan_l3), exp_dl_l3))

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


def _tcp_packet_with_options(
    src_ip: str,
    sport: int,
    dst_ip: str,
    dport: int,
    payload: bytes,
    options: bytes,
    seq: int = 0x12345678,
    ack: int = 0x9ABCDEF0,
    window: int = 65160,
    ip_id: int = 0x4242,
    ttl: int = 64,
    flags: int = 0x18,
) -> bytes:
    assert (len(options) % 4) == 0
    tcp_hdr_len = 20 + len(options)
    tot_len = 20 + tcp_hdr_len + len(payload)
    ip_hdr = bytearray(
        struct.pack(
            "!BBHHHBBH4s4s",
            0x45,
            0x10,
            tot_len,
            ip_id,
            0x4000,
            ttl,
            6,
            0,
            socket.inet_aton(src_ip),
            socket.inet_aton(dst_ip),
        )
    )
    ip_hdr[10:12] = struct.pack("!H", ipv4_checksum(bytes(ip_hdr)))
    data_off = (tcp_hdr_len // 4) << 4
    tcp_hdr = bytearray(
        struct.pack("!HHIIBBHHH", sport, dport, seq, ack, data_off, flags, window, 0, 0) + options
    )
    pseudo = ip_hdr[12:16] + ip_hdr[16:20] + struct.pack("!BBH", 0, 6, len(tcp_hdr) + len(payload))
    tcp_hdr[16:18] = struct.pack("!H", ipv4_checksum(bytes(pseudo) + bytes(tcp_hdr) + payload))
    return bytes(ip_hdr) + bytes(tcp_hdr) + payload


def _udp_packet_zero_csum(
    src_ip: str, sport: int, dst_ip: str, dport: int, payload: bytes, ttl: int = 64
) -> bytes:
    tot_len = 20 + 8 + len(payload)
    ip_hdr = bytearray(
        struct.pack(
            "!BBHHHBBH4s4s",
            0x45,
            0,
            tot_len,
            0x7777,
            0x4000,
            ttl,
            17,
            0,
            socket.inet_aton(src_ip),
            socket.inet_aton(dst_ip),
        )
    )
    ip_hdr[10:12] = struct.pack("!H", ipv4_checksum(bytes(ip_hdr)))
    udp_hdr = struct.pack("!HHHH", sport, dport, 8 + len(payload), 0)
    return bytes(ip_hdr) + udp_hdr + payload


def verify_pcap_and_pcapng_fidelity(folder: Path) -> dict:
    """Self-test P1-2 (PCAPNG if_tsresol ns & binary) and P1-3 (lossless DL TCP options,
    seq/ack/window, IP ID, and UDP zero-checksum preservation)."""
    # 1. PCAPNG nanosecond resolution (if_tsresol = 9): 10 us spacing must NOT become 10,000 us
    tcp_opts = struct.pack("!BBIIBB", 1, 1, 0, 0, 0, 0)[:2] + struct.pack("!BBII", 8, 10, 0x01020304, 0x05060708)
    assert len(tcp_opts) == 12
    dl_tcp_169 = _tcp_packet_with_options(
        "198.51.100.55", 443, "192.168.1.10", 51234, b"X" * 117, tcp_opts, seq=0x11223344, ack=0x55667788
    )
    assert len(dl_tcp_169) == 169
    dl_udp_zero = _udp_packet_zero_csum("198.51.100.56", 5353, "192.168.1.10", 51235, b"U" * 60)
    assert struct.unpack("!H", dl_udp_zero[26:28])[0] == 0

    ng_ns_path = folder / "test_tsresol_ns.pcapng"
    write_pcapng(
        ng_ns_path,
        [(0.0, eth_frame(dl_tcp_169)), (10.0, eth_frame(dl_udp_zero)), (25.5, eth_frame(dl_tcp_169))],
        linktype=DLT_EN10MB,
        tsresol_byte=9,
    )
    recs_ns = read_pcap_or_pcapng(ng_ns_path)
    if abs(recs_ns[1][0] - 10.0) > 1e-3 or abs(recs_ns[2][0] - 25.5) > 1e-3:
        raise RuntimeError(f"PCAPNG ns if_tsresol FAILED: got {[r[0] for r in recs_ns]}, expected [0.0, 10.0, 25.5]")

    # 2. PCAPNG binary resolution (if_tsresol = 0x80 | 20 -> 2^-20 s)
    ng_bin_path = folder / "test_tsresol_bin.pcapng"
    write_pcapng(
        ng_bin_path,
        [(0.0, eth_frame(dl_tcp_169)), (100.0, eth_frame(dl_udp_zero))],
        linktype=DLT_EN10MB,
        tsresol_byte=0x80 | 20,
    )
    recs_bin = read_pcap_or_pcapng(ng_bin_path)
    if abs(recs_bin[1][0] - 100.0) > 2.0:
        raise RuntimeError(f"PCAPNG binary if_tsresol FAILED: got {recs_bin[1][0]}, expected ~100.0 us")

    # 3. Lossless DL re-addressing & exact DNAT round-trip (169 B TCP w/ options + UDP zero csum)
    flows, _rules, pkts, exp, _meta = load_pcap_scenario(ng_ns_path, target_mbps=None)
    assert len(pkts) == 3 and len(flows) == 2
    # Packet 0: 169 B TCP with 12 B options
    if len(pkts[0][2]) != 169 or len(exp[0][2]) != 169:
        raise RuntimeError(f"DL TCP options length lost: in={len(pkts[0][2])} exp={len(exp[0][2])} (expected 169)")
    if exp[0][2][20:] != dl_tcp_169[20:]:
        raise RuntimeError("DL TCP options/seq/ack/csum mismatch after lossless rewrite + DNAT!")
    # Packet 1: UDP with zero checksum
    if struct.unpack("!H", pkts[1][2][26:28])[0] != 0 or struct.unpack("!H", exp[1][2][26:28])[0] != 0:
        raise RuntimeError("DL UDP zero checksum was not preserved!")
    if exp[1][2][20:] != dl_udp_zero[20:]:
        raise RuntimeError("DL UDP payload/header mismatch after lossless rewrite + DNAT!")
    # Timestamps preserved (10 us, 25.5 us -> rounded to int 10, 26)
    if pkts[1][1] != 10 or pkts[2][1] != 26:
        raise RuntimeError(f"PCAPNG unscaled timestamps wrong: {[p[1] for p in pkts]} (expected [0, 10, 26])")

    return {
        "pcapng_ns_delta_us": round(recs_ns[1][0], 3),
        "pcapng_bin_delta_us": round(recs_bin[1][0], 3),
        "dl_tcp_opts_len": len(exp[0][2]),
        "dl_udp_zero_csum_preserved": True,
    }


def write_synthetic_imix_pcap(path: Path, total_packets: int = 480, num_flows: int = 16, seed: int = 2026) -> Path:
    """Generate a synthetic LAN-side mixed-size TCP/UDP .pcap capture for repeatable CI tests.
    Includes TCP with 12-byte Timestamp options and UDP with zero checksum to exercise lossless rewrite."""
    rng = random.Random(seed)
    sizes = [64, 64, 64, 64, 297, 576, 576, 1460, 1460, 1460]
    flows = []
    for i in range(num_flows):
        proto = 17 if (i % 5 == 4) else 6
        flows.append((f"192.168.1.{10 + (i % 16)}", 40000 + i, f"198.51.100.{10 + (i % 200)}", 443 if proto == 6 else 5353, proto))

    tcp_opts = struct.pack("!BBBBII", 1, 1, 8, 10, 0x01020304, 0x05060708)
    records: list[tuple[float, bytes]] = []
    t_us = 0.0
    for k in range(total_packets):
        lip, lp, rip, rp, proto = flows[k % num_flows]
        sz = sizes[k % len(sizes)]
        is_dl = (k % 3) != 0
        if proto == 6:
            if (k % 7) == 0 and sz >= 64:
                pl = bytes([0x41 + (k % 26)]) * max(0, sz - 52)
                if is_dl:
                    l3 = _tcp_packet_with_options(rip, rp, lip, lp, pl, tcp_opts, seq=0x1000 + k, ack=0x2000 + k)
                else:
                    l3 = _tcp_packet_with_options(lip, lp, rip, rp, pl, tcp_opts, seq=0x3000 + k, ack=0x4000 + k)
            else:
                pl = bytes([0x41 + (k % 26)]) * max(0, sz - 40)
                l3 = tcp_packet(rip, rp, lip, lp, pl) if is_dl else tcp_packet(lip, lp, rip, rp, pl)
        else:
            pl = bytes([0x61 + (k % 26)]) * max(0, sz - 28)
            if (k % 10) == 4:
                l3 = _udp_packet_zero_csum(rip, rp, lip, lp, pl) if is_dl else _udp_packet_zero_csum(lip, lp, rip, rp, pl)
            else:
                l3 = udp_packet(rip, rp, lip, lp, pl) if is_dl else udp_packet(lip, lp, rip, rp, pl)
        records.append((t_us, eth_frame(l3)))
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
    warmup_packets: int = 0,
    pkt_bytes: int = 297,
    target_mbps: float = 330.0,
    distribution: str = "zipf",
    zipf_s: float = 1.2,
    static_rule_count: int = 16,
    framing: IngressFraming | None = None,
    seed: int = 9400,
):
    """Large concurrent flow table benchmark (up to 4096 flows across 16 LAN clients)
    supporting Zipf (realistic elephant+mice) and Uniform (worst-case SW cache thrashing)
    with optional warmup window and exact unique-flow touch telemetry."""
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
    touched_all: set[int] = set()
    touched_steady: set[int] = set()

    total_pkts = warmup_packets + total_packets
    for k in range(total_pkts):
        if cdf is not None:
            u = rng.random()
            f_i = min(num_flows - 1, bisect.bisect_left(cdf, u))
        else:
            f_i = rng.randrange(num_flows)
        touched_all.add(f_i)
        if k >= warmup_packets:
            touched_steady.add(f_i)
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
        "warmup_packets": warmup_packets,
        "steady_packets": total_packets,
        "packets": total_pkts,
        "unique_flows_touched": len(touched_all),
        "unique_flows_touched_steady": len(touched_steady),
        "pkt_bytes": pkt_bytes,
        "target_mbps": target_mbps,
        "static_rules": len(static_rules),
    }
    return flows, static_rules, packets, expected, meta
