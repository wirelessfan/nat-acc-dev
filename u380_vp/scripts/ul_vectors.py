"""Ethernet capture adapter and independent, full-recompute IPv4 SNAT reference."""
from collections import Counter
from ipaddress import IPv4Address
from pathlib import Path
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory

ETHERNET = 1
RAW_IP = 101
TCP = 6
UDP = 17
ETH = bytes.fromhex("020000000001 020000000002 0800")
PCAP = {
    bytes.fromhex("d4c3b2a1"): ("<", 1),
    bytes.fromhex("a1b2c3d4"): (">", 1),
    bytes.fromhex("4d3cb2a1"): ("<", 1000),
    bytes.fromhex("a1b23c4d"): (">", 1000),
}


def write_pcap(path, records, linktype):
    with path.open("wb") as output:
        output.write(struct.pack("<IHHIIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, linktype))
        for us, data in records:
            seconds, fraction = divmod(us, 1_000_000)
            output.write(struct.pack("<IIII", seconds, fraction, len(data), len(data)))
            output.write(data)


def read_pcap(path):
    with path.open("rb") as source:
        header = source.read(24)
        magic = header[:4]
        if magic == bytes.fromhex("0a0d0d0a"):
            editcap = shutil.which("editcap") or Path("C:/Program Files/Wireshark/editcap.exe")
            if not Path(editcap).is_file():
                raise ValueError("PCAPNG requires Wireshark editcap or export as Ethernet PCAP")
            with TemporaryDirectory() as folder:
                converted = Path(folder) / "capture.pcap"
                subprocess.run([editcap, "-F", "pcap", path, converted], check=True)
                yield from read_pcap(converted)
            return
        if len(header) != 24 or magic not in PCAP:
            raise ValueError("Invalid PCAP header")
        endian, divisor = PCAP[magic]
        if struct.unpack_from(endian + "I", header, 20)[0] != ETHERNET:
            raise ValueError("Expected Ethernet (LINKTYPE_ETHERNET)")
        while block := source.read(16):
            if len(block) != 16:
                raise ValueError("Truncated packet record")
            sec, subsec, size, original = struct.unpack(endian + "IIII", block)
            if size > 262144 or size > original or subsec >= 1_000_000 * divisor:
                raise ValueError("Invalid PCAP record length or timestamp")
            frame = source.read(size)
            if len(frame) != size:
                raise ValueError("Truncated packet data")
            yield sec * 1_000_000 + subsec // divisor, frame, size < original


def checksum(data):
    padded = data + b"\0" * (len(data) % 2)
    total = sum(word[0] for word in struct.iter_unpack("!H", padded))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def recompute(ip):
    ip = bytearray(ip)
    ip[10:12] = b"\0\0"
    struct.pack_into("!H", ip, 10, checksum(ip[:20]))
    udp = ip[9] == UDP
    if udp and ip[26:28] == b"\0\0":
        return bytes(ip)  # IPv4 UDP checksums may be disabled.
    offset = 26 if udp else 36
    ip[offset:offset + 2] = b"\0\0"
    pseudo = ip[12:20] + struct.pack("!BBH", 0, ip[9], len(ip) - 20)
    value = checksum(pseudo + ip[20:])
    struct.pack_into("!H", ip, offset, 65535 if udp and value == 0 else value)
    return bytes(ip)


def filter_reason(frame, lan_ip):
    if frame[12:14] != b"\x08\x00":
        return "non_ipv4_or_vlan"
    ip = frame[14:]
    if len(ip) < 20 or ip[0] != 0x45:
        return "ip_header_or_options"
    if lan_ip and ip[12:16] != lan_ip.packed:
        return "other_source"
    if int.from_bytes(ip[6:8], "big") & 0xbfff:
        return "fragment_or_reserved"
    size = int.from_bytes(ip[2:4], "big")
    if size > 1500:
        return "over_mtu"
    if size < 28 or size > len(ip):
        return "invalid_ip_length"
    if ip[9] == TCP:
        if size < 40 or not 20 <= (ip[32] >> 4) * 4 <= size - 20:
            return "invalid_tcp_length"
    elif ip[9] == UDP:
        if int.from_bytes(ip[24:26], "big") != size - 20:
            return "invalid_udp_length"
    else:
        return "other_protocol"
    return None


def prepare(path, lan_ip, limit):
    records = []
    skipped = Counter()
    repaired = 0
    for timestamp, frame, truncated in read_pcap(path):
        reason = "truncated" if truncated else filter_reason(frame, lan_ip)
        if reason:
            skipped[reason] += 1
            continue
        ip = frame[14:14 + int.from_bytes(frame[16:18], "big")]
        normalized = recompute(ip)
        repaired += normalized != ip
        if not records:
            origin = timestamp
        # Preserve capture order when several queues timestamp out of order.
        elapsed = max(records[-1][0] if records else 0, timestamp - origin)
        records.append((elapsed, frame[:14] + normalized))
        if len(records) >= limit:
            break
    if not records:
        raise ValueError(f"No eligible frames. Skipped {dict(skipped)}")
    return records, dict(skipped), repaired


def demo(workload, packets=1000):
    def frame(proto=TCP, sport=50007, ttl=64, flags=0x18, enabled=True, seq=100):
        payload = bytes(range(256)) + b"!"
        if proto == TCP:
            l4 = struct.pack("!HHIIHHHH", sport, 443, seq, 900, 0x5000 | flags, 8192, 0, 0)
            if flags == 2:
                payload = b""
        else:
            payload = b"natacc-udp!"
            l4 = struct.pack("!HHHH", sport, 443, 8 + len(payload), int(enabled))
        ip = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(l4) + len(payload), 7, 0x4000, ttl, proto, 0)
        addresses = IPv4Address("192.168.1.12").packed + IPv4Address("8.8.8.8").packed
        return ETH + recompute(ip + addresses + l4 + payload)

    if workload == "single-flow":
        return [(i * 20, frame(seq=100 + 257 * i)) for i in range(packets)]
    if workload == "interleaved":
        return [(i * 5, frame(sport=50000 + i % 16, seq=100 + 257 * (i // 16)))
                for i in range(packets)]
    frames = [frame(), frame(seq=357), frame(seq=614), frame(UDP), frame(UDP, enabled=False),
              frame(ttl=1), frame(sport=50008, flags=2), frame(sport=50009)]
    return [(i * 25, data) for i, data in enumerate(frames)]


def tuple_key(ip):
    sport, dport = struct.unpack_from("!HH", ip, 20)
    return (str(IPv4Address(ip[12:16])), sport, str(IPv4Address(ip[16:20])), dport, ip[9])


def punt(ip):
    if ip[8] <= 1:
        return "PUNT_TTL"
    if ip[9] == TCP and (ip[33] & 0x17) != 0x10:
        return "PUNT_TCP_CONTROL"
    return None


FIELDS = ("src", "sport", "dst", "dport", "proto")


def seed(records):
    keys = dict.fromkeys(tuple_key(frame[14:]) for _, frame in records if not punt(frame[14:]))
    flows = []
    for i, key in enumerate(keys):
        index = (7 + i) % 8192
        flows.append(dict(zip(FIELDS, key), index=index, port_gen=index % 4))
    return {"wan_ip": "203.0.113.7", "flows": flows}


def validate(state):
    IPv4Address(state["wan_ip"])
    mapping = {}
    indices = set()
    for flow in state["flows"]:
        key = tuple(flow[field] for field in FIELDS)
        src, sport, dst, dport, proto = key
        if not isinstance(src, str) or not isinstance(dst, str):
            raise ValueError("Flow addresses must be dotted IPv4 strings")
        IPv4Address(src)
        IPv4Address(dst)
        idx, gen = flow["index"], flow["port_gen"]
        if (any(type(n) is not int for n in (sport, dport, proto, idx, gen)) or
                not 0 <= sport <= 65535 or not 0 <= dport <= 65535 or proto not in (TCP, UDP) or
                not 0 <= idx < 8192 or not 0 <= gen < 4 or idx in indices or key in mapping):
            raise ValueError(f"Invalid or duplicate flow {flow}")
        indices.add(idx)
        mapping[key] = (idx, gen)
    if len({key[0] for key in mapping}) > 16:
        raise ValueError("More than 16 clients. Use --lan-ip to select the uplink source")
    return mapping


def reference(frame, mapping, wan):
    ip = frame[14:]
    action = punt(ip)
    if action:
        return action, b""
    flow = mapping.get(tuple_key(ip))
    if flow is None:
        return "PUNT_INDEX", b""
    # Independent V0.6.3 port permutation and complete L3/L4 checksum rebuild.
    index, generation = flow
    port = 32768 + 4 * (((index * 2653) & 8191) ^ 0x15A3) + generation
    packet = bytearray(ip)
    packet[8] -= 1
    packet[12:16] = wan.packed
    struct.pack_into("!H", packet, 20, port)
    return "FORWARD", recompute(packet)
